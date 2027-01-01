// BitXR settings app: turns the layer and VRS on and off and tunes the mask.
//
// Everything goes through the same files the layer uses:
//  - bitxr.ini: written in place (only the keys changed here), which the
//    layer picks up live;
//  - the layer's registry entry (HKCU or HKLM implicit API layer): only its enabled
//    flag is flipped, it is never added or removed;
//  - bitxr.log: read to show whether DCS runs with the layer right now.
//
// Test overrides: BITXR_CONFIG (ini path), BITXR_LOG (log path),
// BITXR_UI_REGKEY (registry key under HKCU). Command line:
//   bitxr_ui.exe [--page home|geometry|view|ssao|ptt|tips|about] [--screenshot out.png [--scroll n] [--click x,y ...]]

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#include "../tilt_buttons.h"
#include "../config.h"
#include "../log.h"
#include "../dcs_binding.h"
#include "../mask.h"
#include "../pacing_shared.h"
#include "../ptt_shared.h"
#include "install.h"
#include "../eye_status.h"
#include "vrsetup.h"
#include "fov.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

using Microsoft::WRL::ComPtr;
using namespace bitxr;

// The MSI variant (cmake -DBITXR_MSI=ON): the app ships inside the BitXR MSI,
// without the embedded layer, and leaves installing and uninstalling to it.
#ifdef BITXR_MSI
constexpr bool kMsiBuild = true;
#else
constexpr bool kMsiBuild = false;
#endif

namespace {

// ------------------------------------------------------------------ colours
ImU32 rgb(int r, int g, int b, int a = 255) { return IM_COL32(r, g, b, a); }
ImVec4 rgbv(int r, int g, int b, int a = 255) { return ImVec4(r / 255.f, g / 255.f, b / 255.f, a / 255.f); }

// Palette roles; set by applyTheme (rosepine by default, --theme picks another).
ImU32 kSageTop = rgb(190, 208, 194), kSageBottom = rgb(146, 179, 160);  // window background gradient
ImU32 kNavBg = rgb(236, 238, 228), kCard = rgb(250, 248, 240), kCardEdge = rgb(225, 226, 214);
ImU32 kInk = rgb(30, 38, 33), kInkSoft = rgb(92, 104, 96), kOrange = rgb(206, 104, 48);  // text, labels
ImU32 kPine = rgb(47, 75, 59), kPineText = rgb(244, 246, 240);  // active nav item, switch on
ImU32 kGrey = rgb(222, 226, 220), kGreyText = rgb(110, 118, 112);  // inactive badge/button
ImU32 kPeach = rgb(232, 170, 134), kPeachHot = rgb(214, 128, 82);  // lit button/badge
ImU32 kAlert = rgb(200, 70, 58);  // badge: adaptive has SSAO off

ImU32 hex(uint32_t v) { return rgb((v >> 16) & 255, (v >> 8) & 255, v & 255); }
// Blend of two palette colours (t = 0: a, 1: b), so hover shades follow the theme.
ImU32 mix(ImU32 a, ImU32 b, float t) {
    ImVec4 x = ImGui::ColorConvertU32ToFloat4(a), y = ImGui::ColorConvertU32ToFloat4(b);
    return ImGui::ColorConvertFloat4ToU32(
        ImVec4(x.x + (y.x - x.x) * t, x.y + (y.y - x.y) * t, x.z + (y.z - x.z) * t, x.w + (y.w - x.w) * t));
}
// Card shadow: the theme's ink, very faint.
ImU32 shadow() { return (kInk & ~IM_COL32_A_MASK) | (28u << IM_COL32_A_SHIFT); }

// Light themes from well-known open palettes, mapped onto the roles above.
void applyTheme(const std::wstring& name) {
    struct Theme {
        const wchar_t* name;
        uint32_t top, bottom, nav, card, edge, ink, soft, label, active, activeText, grey, greyText, lit, litHot;
    };
    static const Theme themes[] = {
        // The original sage look.
        {L"sage", 0xbed0c2, 0x92b3a0, 0xeceee4, 0xfaf8f0, 0xe1e2d6, 0x1e2621, 0x5c6860, 0xce6830, 0x2f4b3b,
         0xf4f6f0, 0xdee2dc, 0x6e7670, 0xe8aa86, 0xd68052},
        // Everforest light (sainnhe): cream, sage, soft green, orange.
        {L"everforest", 0xe6e2cc, 0xbdc3af, 0xf4f0d9, 0xfdf6e3, 0xe0dcc7, 0x5c6a72, 0x829181, 0xf57d26, 0x35a77c,
         0xfdf6e3, 0xefebd4, 0x939f91, 0xf57d26, 0xe06a12},
        // Gruvbox light (morhetz): warm cream, earthy orange, aqua green.
        {L"gruvbox", 0xebdbb2, 0xd5c4a1, 0xf2e5bc, 0xfbf1c7, 0xd5c4a1, 0x3c3836, 0x7c6f64, 0xaf3a03, 0x427b58,
         0xfbf1c7, 0xebdbb2, 0x928374, 0xd65d0e, 0xaf3a03},
        // Rose Pine Dawn, with a deeper background and stronger accents: cream, rose, pine.
        {L"rosepine", 0xe8ddd3, 0xc9c1c4, 0xf2e9e1, 0xfffaf3, 0xdfdad9, 0x464261, 0x6e6a86, 0xb4637a, 0x286983,
         0xfffaf3, 0xece4dc, 0x8b86a0, 0xb4637a, 0x9a4e66},
        // Solarized light (Ethan Schoonover): cream base, blue and cyan, no orange.
        {L"solarized", 0xeee8d5, 0xd6cfb8, 0xf5efdc, 0xfdf6e3, 0xe4ddc8, 0x073642, 0x657b83, 0x6c71c4, 0x268bd2,
         0xfdf6e3, 0xeee8d5, 0x93a1a1, 0x2aa198, 0x1f8a83},
        // Catppuccin Latte: cool off-white, mauve and teal.
        {L"catppuccin", 0xe6e9ef, 0xccd0da, 0xe6e9ef, 0xeff1f5, 0xdce0e8, 0x4c4f69, 0x6c6f85, 0x8839ef, 0x179299,
         0xeff1f5, 0xdce0e8, 0x8c8fa1, 0x7287fd, 0x5a6fe8},
        // Nord, light variant (Snow Storm with Frost accents): blue-grey, calm blues.
        {L"nord", 0xe5e9f0, 0xc9d1de, 0xe5e9f0, 0xeceff4, 0xd8dee9, 0x2e3440, 0x4c566a, 0x5e81ac, 0x5e81ac,
         0xeceff4, 0xdde3ec, 0x7b88a1, 0x5f97ad, 0x4f8499},
    };
    for (const Theme& th : themes) {
        if (name != th.name) continue;
        kSageTop = hex(th.top), kSageBottom = hex(th.bottom), kNavBg = hex(th.nav), kCard = hex(th.card);
        kCardEdge = hex(th.edge), kInk = hex(th.ink), kInkSoft = hex(th.soft), kOrange = hex(th.label);
        kPine = hex(th.active), kPineText = hex(th.activeText), kGrey = hex(th.grey), kGreyText = hex(th.greyText);
        kPeach = hex(th.lit), kPeachHot = hex(th.litHot);
    }
}

// Debug tint colours per rate, as in the layer's overlay and mask PNGs.
// By rate: 1x1, 2x1, 1x2, 2x2, 4x2, 2x4, 4x4. 2x1 and 1x2 are both "VRS x2" in the legend.
const ImU32 kRateColour[7] = {rgb(70, 74, 72),   rgb(70, 186, 92),  rgb(70, 186, 92), rgb(236, 206, 60),
                              rgb(240, 140, 40), rgb(240, 140, 40), rgb(240, 140, 40)};

ImFont *g_body, *g_bodyBold, *g_title, *g_small;
float g_scale = 1.0f;
float S(float v) { return v * g_scale; }

// Layout: card padding and corner radii (cards, and controls such as
// buttons, badges, switches and sliders).
float padX() { return S(18); }
float padY() { return S(16); }
const float kCardR = 10, kCtrlR = 6;

// ------------------------------------------------------------------ files
std::wstring envOr(const wchar_t* name, const std::wstring& def) {
    wchar_t buf[MAX_PATH];
    return GetEnvironmentVariableW(name, buf, MAX_PATH) > 0 ? std::wstring(buf) : def;
}

std::wstring localAppData() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    return n ? std::wstring(buf) : L".";
}

std::wstring iniPath() { return configPath(); }
std::wstring logPath() { return envOr(L"BITXR_LOG", localAppData() + L"\\BitXR\\bitxr.log"); }

uint64_t fileTime(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return 0;
    return (uint64_t(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime;
}

// Changes when either ini does.
uint64_t settingsTime() {
    return fileTime(iniPath()) + fileTime(pttConfigPath()) + fileTime(keysConfigPath()) + fileTime(eyeConfigPath());
}

uint64_t nowFileTime() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

std::string readShared(const std::wstring& path, size_t maxBytes) {
    // The layer holds the log open for writing; share everything.
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER size{};
    GetFileSizeEx(h, &size);
    std::string out;
    size_t n = (size_t)std::min<LONGLONG>(size.QuadPart, (LONGLONG)maxBytes);
    out.resize(n);
    DWORD got = 0;
    if (n) ReadFile(h, out.data(), (DWORD)n, &got, nullptr);
    out.resize(got);
    CloseHandle(h);
    return out;
}

std::wstring widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

void writeKey(const wchar_t* section, const wchar_t* key, const std::string& value) {
    WritePrivateProfileStringW(section, key, widen(value).c_str(), iniPath().c_str());
}

// Push-to-talk's own ini, made with its first change.
void writePttKey(const wchar_t* section, const wchar_t* key, const std::string& value) {
    const std::wstring path = pttConfigPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        if (FILE* f = _wfopen(path.c_str(), L"w")) {
            fputs("; BitXR's push-to-talk settings, written by the settings app. Installing a new\n"
                  "; version keeps this file. bitxr.ini.example explains the keys.\n"
                  "[ptt]\n",
                  f);
            fclose(f);
        }
    }
    WritePrivateProfileStringW(section, key, widen(value).c_str(), path.c_str());
}

// Eye tracking's own ini, likewise. False: not saved.
bool writeEyeKey(const wchar_t* key, const std::string& value) {
    const std::wstring path = eyeConfigPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        if (FILE* f = _wfopen(path.c_str(), L"w")) {
            fputs("; BitXR's eye tracking settings, written by the settings app. Installing a new\n"
                  "; version keeps this file. bitxr.ini.example explains the keys.\n"
                  "[eye]\n",
                  f);
            fclose(f);
        }
    }
    return WritePrivateProfileStringW(L"eye", key, widen(value).c_str(), path.c_str());
}

// The keyboard shortcuts' own ini, likewise.
void writeHotkey(const wchar_t* key, const std::string& value) {
    const std::wstring path = keysConfigPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        if (FILE* f = _wfopen(path.c_str(), L"w")) {
            fputs("; BitXR's keyboard shortcuts, written by the settings app. Installing a new\n"
                  "; version keeps this file. bitxr.ini.example explains the keys.\n"
                  "[keys]\n",
                  f);
            fclose(f);
        }
    }
    WritePrivateProfileStringW(L"keys", key, widen(value).c_str(), path.c_str());
}

// Tidies the ini: removes settings BitXR no longer reads (vrs_mask, the radial
// mask's [mask.radial] section and its old flat vrs_* keys, binocular center_x),
// and rewrites the old fraction keys inner/outer/center_y as degrees.
void dropObsoleteKeys() {
    const std::wstring ini = iniPath();
    wchar_t buf[64];
    auto has = [&](const wchar_t* sec, const wchar_t* key) {
        GetPrivateProfileStringW(sec, key, L"", buf, 64, ini.c_str());
        return buf[0] != 0;
    };
    for (const wchar_t* k : {L"vrs_mask", L"vrs_inner", L"vrs_outer", L"vrs_mid_rate", L"vrs_far_rate", L"vrs_center_x",
                             L"vrs_center_y"})
        if (has(L"bitxr", k)) WritePrivateProfileStringW(L"bitxr", k, nullptr, ini.c_str());
    if (has(L"mask.binocular", L"center_x")) WritePrivateProfileStringW(L"mask.binocular", L"center_x", nullptr, ini.c_str());
    wchar_t keys[256];
    if (GetPrivateProfileSectionW(L"mask.radial", keys, 256, ini.c_str()) > 0)
        WritePrivateProfileStringW(L"mask.radial", nullptr, nullptr, ini.c_str());
    const wchar_t* sec = L"mask.binocular";
    if (has(sec, L"inner") || has(sec, L"outer") || has(sec, L"center_y")) {
        const Config c = loadConfig();  // converts the old keys
        struct {
            const wchar_t *oldKey, *newKey;
            float deg;
        } keys2[] = {{L"inner", L"inner_deg", c.vrsInner}, {L"outer", L"outer_deg", c.vrsOuter},
                     {L"center_y", L"center_y_deg", c.vrsCenterY}};
        for (auto& k : keys2) {
            if (!has(sec, k.oldKey)) continue;
            if (!has(sec, k.newKey)) {
                wchar_t v[32];
                swprintf(v, 32, L"%.0f", k.deg);
                WritePrivateProfileStringW(sec, k.newKey, v, ini.c_str());
            }
            WritePrivateProfileStringW(sec, k.oldKey, nullptr, ini.c_str());
        }
    }
    // [effects]: the water pass's keys were x_foveate / x_off; sss_* went
    // when that pass turned out to be water.
    for (const wchar_t* k : {L"sss_off", L"sss_foveate"})
        if (has(L"effects", k)) WritePrivateProfileStringW(L"effects", k, nullptr, ini.c_str());
    struct {
        const wchar_t *oldKey, *newKey;
    } fx[] = {{L"x_foveate", L"water_foveate"}, {L"x_off", L"water_off"}};
    for (auto& k : fx) {
        if (!has(L"effects", k.oldKey)) continue;
        if (!has(L"effects", k.newKey)) {
            GetPrivateProfileStringW(L"effects", k.oldKey, L"", buf, 64, ini.c_str());
            WritePrivateProfileStringW(L"effects", k.newKey, buf, ini.c_str());
        }
        WritePrivateProfileStringW(L"effects", k.oldKey, nullptr, ini.c_str());
    }
}

std::string fmt(const char* f, double v) {
    char b[32];
    snprintf(b, sizeof(b), f, v);
    return b;
}

// ------------------------------------------------------------------ log
struct LogState {
    bool exists = false;
    bool fresh = false;      // written in the last 15 s
    bool attached = false;   // the layer attached to an app this session
    std::string app;         // e.g. DCS.exe
    std::string stats;       // last stats line, without the timestamp
    double fps = 0, passes = 0;
    bool vrsOn = false;
    int eyeW = 0, eyeH = 0;
    bool haveTan = false;
    float tan[2][4] = {};
    float ipd = 0.063f;
    bool performance = false;  // [effects] adaptive stepped down right now
    bool ssaoSkip = false;     // [effects] adaptive stage 2: SSAO off right now
    bool fovTaken = false;     // [fov] in use in this run
};

LogState readLog() {
    LogState s;
    std::wstring path = logPath();
    uint64_t t = fileTime(path);
    if (!t) return s;
    s.exists = true;
    s.fresh = nowFileTime() - t < 15ull * 10000000ull;
    std::string text = readShared(path, 8u << 20);
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        if (line.size() < 14) continue;
        const char* body = line.c_str() + 13;  // after "hh:mm:ss.mmm "
        if (strncmp(body, "BitXR ", 6) == 0) {
            const char* at = strstr(body, "attached to ");
            if (at) {
                s.attached = true;
                s.fovTaken = false;
                s.performance = false;
                s.ssaoSkip = false;
                s.app = std::string(at + 12);
                size_t sp = s.app.find(' ');
                if (sp != std::string::npos) s.app.resize(sp);
            }
        } else if (strncmp(body, "stats ", 6) == 0) {
            s.stats = body;
            const char* p = strstr(body, "per-eye ");
            if (p) sscanf(p, "per-eye %dx%d", &s.eyeW, &s.eyeH);
            s.vrsOn = strstr(body, "vrs on") != nullptr;
            p = strstr(body, "vrs on, ");
            s.passes = p ? atof(p + 8) : 0;
            p = strstr(body, " fps)");
            if (p) {
                const char* q = p;
                while (q > body && q[-1] != '(') q--;
                s.fps = atof(q);
            }
        } else if (strncmp(body, "effects: performance mode ", 26) == 0) {
            // "on (...)" / "off (...)"; not "saves ...".
            if (strncmp(body + 26, "on ", 3) == 0) s.performance = true;
            else if (strncmp(body + 26, "off ", 4) == 0) s.performance = s.ssaoSkip = false;
        } else if (strncmp(body, "effects: adaptive SSAO ", 23) == 0) {
            // "off (...)" / "on (...)"; not "off saves ...".
            if (strncmp(body + 23, "off (", 5) == 0) s.ssaoSkip = true;
            else if (strncmp(body + 23, "on (", 4) == 0) s.ssaoSkip = false;
        } else if (strncmp(body, "fov: left eye's edges for DCS", 29) == 0) {
            s.fovTaken = true;
        } else if (strncmp(body, "first frame: per-eye ", 21) == 0) {
            sscanf(body + 21, "%dx%d", &s.eyeW, &s.eyeH);
        } else if (strncmp(body, "vrs: eye FOV tangents ", 22) == 0) {
            float ipdMm = 63;
            if (sscanf(body + 22, "L %f/%f/%f/%f R %f/%f/%f/%f, IPD %f", &s.tan[0][0], &s.tan[0][1], &s.tan[0][2],
                       &s.tan[0][3], &s.tan[1][0], &s.tan[1][1], &s.tan[1][2], &s.tan[1][3], &ipdMm) >= 8) {
                s.haveTan = true;
                s.ipd = ipdMm / 1000.0f;
            }
        }
    }
    return s;
}

// ------------------------------------------------------------------ widgets
void spacedText(ImDrawList* dl, ImVec2 p, ImU32 col, const char* text, float spacing) {
    ImFont* f = ImGui::GetFont();
    float size = ImGui::GetFontSize();
    for (const char* c = text; *c; c++) {
        char ch[2] = {*c, 0};
        dl->AddText(f, size, p, col, ch);
        p.x += f->CalcTextSizeA(size, FLT_MAX, 0, ch).x + spacing;
    }
}

float spacedWidth(const char* text, float spacing) {
    ImFont* f = ImGui::GetFont();
    float w = 0;
    for (const char* c = text; *c; c++) {
        char ch[2] = {*c, 0};
        w += f->CalcTextSizeA(ImGui::GetFontSize(), FLT_MAX, 0, ch).x + spacing;
    }
    return w - spacing;
}

// Orange letter-spaced section label.
void sectionLabel(const char* text) {
    ImGui::PushFont(g_small);
    ImVec2 p = ImGui::GetCursorScreenPos();
    spacedText(ImGui::GetWindowDrawList(), p, kOrange, text, S(2.2f));
    ImGui::Dummy(ImVec2(spacedWidth(text, S(2.2f)), ImGui::GetFontSize()));
    ImGui::PopFont();
}

// Pill badge, right-aligned when 'right' > 0 (x of its right edge).
// Pill with letter-spaced text; at least minW wide, text centred.
float badge(ImVec2 at, const char* text, ImU32 bg, ImU32 fg, float minW = 0) {
    ImGui::PushFont(g_small);
    float tw = spacedWidth(text, S(1.6f));
    float w = std::max(tw + S(28), minW), h = ImGui::GetFontSize() + S(12);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(at, ImVec2(at.x + w, at.y + h), bg, S(kCtrlR));
    spacedText(dl, ImVec2(at.x + (w - tw) * 0.5f, at.y + S(6)), fg, text, S(1.6f));
    ImGui::PopFont();
    return w;
}

float badgeWidth(const char* text) {
    ImGui::PushFont(g_small);
    float w = spacedWidth(text, S(1.6f)) + S(28);
    ImGui::PopFont();
    return w;
}

// Rounded card behind a group: call beginCard, draw content, endCard.
struct CardScope {
    ImVec2 start;
    float width;
};
CardScope beginCard(float width) {
    CardScope c{ImGui::GetCursorScreenPos(), width};
    ImGui::GetWindowDrawList()->ChannelsSplit(2);
    ImGui::GetWindowDrawList()->ChannelsSetCurrent(1);
    ImGui::SetCursorScreenPos(ImVec2(c.start.x + padX(), c.start.y + padY()));
    ImGui::BeginGroup();
    ImGui::PushItemWidth(width - 2 * padX());
    // Wrap text at the card's inner edge (wrap positions are relative to the window).
    ImGui::PushTextWrapPos(c.start.x + width - padX() - ImGui::GetWindowPos().x + ImGui::GetScrollX());
    return c;
}
void endCard(const CardScope& c, ImU32 fill = kCard) {
    ImGui::PopTextWrapPos();
    ImGui::PopItemWidth();
    ImGui::EndGroup();
    ImVec2 end = ImGui::GetItemRectMax();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->ChannelsSetCurrent(0);
    ImVec2 max(c.start.x + c.width, end.y + padY());
    dl->AddRectFilled(ImVec2(c.start.x + S(1), c.start.y + S(3)), ImVec2(max.x + S(1), max.y + S(3)),
                      shadow(), S(kCardR));  // soft shadow
    dl->AddRectFilled(c.start, max, fill, S(kCardR));
    dl->AddRect(c.start, max, kCardEdge, S(kCardR));
    dl->ChannelsMerge();
    ImGui::SetCursorScreenPos(ImVec2(c.start.x, max.y + S(12)));
    ImGui::Dummy(ImVec2(c.width, 0));
}

// iOS-style switch. Returns true when clicked.
bool toggle(const char* id, bool on, bool enabled = true) {
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = S(52), h = S(28);
    ImGui::InvisibleButton(id, ImVec2(w, h));
    bool clicked = enabled && ImGui::IsItemClicked();
    bool hover = enabled && ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImU32 track = !enabled ? kGrey : on ? (hover ? mix(kPine, kInk, 0.2f) : kPine) : (hover ? mix(kGrey, kInkSoft, 0.15f) : kGrey);
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), track, S(kCtrlR + 1));
    float kx = on ? p.x + w - h * 0.5f : p.x + h * 0.5f, kr = h * 0.5f - S(3);
    dl->AddRectFilled(ImVec2(kx - kr, p.y + S(3)), ImVec2(kx + kr, p.y + h - S(3)),
                      enabled ? rgb(255, 255, 255) : rgb(240, 240, 236), S(kCtrlR - 1));
    return clicked;
}

// One settings row: title + description on the left, a switch on the right.
bool switchRow(const char* id, const char* title, const char* desc, bool on, bool enabled, float width) {
    ImVec2 start = ImGui::GetCursorScreenPos();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width - S(90));
    ImGui::PushFont(g_bodyBold);
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kInkSoft));
    ImGui::TextUnformatted(desc);
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    ImVec2 after = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(start.x + width - S(56), start.y + S(6)));
    bool clicked = toggle(id, on, enabled);
    ImGui::SetCursorScreenPos(after);
    return clicked;
}

// A rounded button: primary (lit, like Reset) or secondary (grey).
float buttonWidth(const char* label) {
    ImGui::PushFont(g_bodyBold);
    float w = ImGui::CalcTextSize(label).x + S(36);
    ImGui::PopFont();
    return w;
}

bool button(const char* id, const char* label, ImVec2 p, bool enabled, bool primary) {
    ImGui::PushFont(g_bodyBold);
    ImVec2 ts = ImGui::CalcTextSize(label);
    float w = ts.x + S(36), h = S(38);
    ImGui::SetCursorScreenPos(p);
    bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h)) && enabled;
    bool hov = enabled && ImGui::IsItemHovered();
    ImU32 bg = !enabled ? kGrey : primary ? (hov ? kPeachHot : kPeach) : (hov ? mix(kGrey, kInkSoft, 0.15f) : kGrey);
    ImU32 fg = !enabled ? kGreyText : primary ? rgb(255, 255, 255) : kInk;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), bg, S(kCtrlR));
    dl->AddText(ImVec2(p.x + S(18), p.y + (h - ts.y) * 0.5f), fg, label);
    ImGui::PopFont();
    return clicked;
}

// One settings row with buttons on the right instead of a switch. Returns the
// index of the clicked button, or -1.
struct RowButton {
    const char* label;
    bool primary;
};
int buttonRow(const char* id, const char* title, const char* desc, const RowButton* buttons, int count, bool enabled,
              float width) {
    float bw = 0;
    for (int i = 0; i < count; i++) bw += buttonWidth(buttons[i].label) + (i ? S(8) : 0);
    ImVec2 start = ImGui::GetCursorScreenPos();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width - bw - S(24));
    ImGui::PushFont(g_bodyBold);
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kInkSoft));
    ImGui::TextUnformatted(desc);
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    ImVec2 after = ImGui::GetCursorScreenPos();
    int clicked = -1;
    float x = start.x + width - bw;
    ImGui::PushID(id);
    for (int i = 0; i < count; i++) {
        ImGui::PushID(i);
        if (button("##b", buttons[i].label, ImVec2(x, start.y + S(2)), enabled, buttons[i].primary)) clicked = i;
        ImGui::PopID();
        x += buttonWidth(buttons[i].label) + S(8);
    }
    ImGui::PopID();
    ImGui::SetCursorScreenPos(ImVec2(after.x, std::max(after.y, start.y + S(46))));
    return clicked;
}

void divider(float width) {
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(width, S(8)));
    ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x, p.y + S(4)), ImVec2(p.x + width, p.y + S(4)), kCardEdge, S(1));
    ImGui::Dummy(ImVec2(width, S(6)));
}

void softText(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kInkSoft));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

// A paragraph of soft text that starts with a few bold words.
void leadText(float width, const char* lead, const char* text) {
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float lineH = ImGui::GetTextLineHeight();
    // Not CalcTextSize, which rounds each word up and spreads the line.
    auto widthOf = [](const char* a, const char* b) {
        return ImGui::GetFont()->CalcTextSizeA(ImGui::GetFontSize(), FLT_MAX, 0, a, b).x;
    };
    float x = 0, y = 0;
    for (const char* run : {lead, text}) {
        const bool bold = run == lead;
        ImGui::PushFont(bold ? g_bodyBold : g_body);
        for (const char* w = run; *w;) {
            const char* e = w;
            while (*e && *e != ' ') e++;
            const float ww = widthOf(w, e);
            if (x > 0 && x + ww > width) x = 0, y += lineH;
            ImGui::GetWindowDrawList()->AddText(ImVec2(p0.x + x, p0.y + y), bold ? kInk : kInkSoft, w, e);
            x += ww + widthOf(" ", nullptr);
            w = *e ? e + 1 : e;
        }
        ImGui::PopFont();
    }
    ImGui::Dummy(ImVec2(width, y + lineH));
}

// Segmented pill control; returns the new index.
int segmented(const char* id, const char* const* items, int count, int current) {
    ImGui::PushID(id);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float h = S(38), pad = S(4);
    float itemW = S(150);
    dl->AddRectFilled(p, ImVec2(p.x + itemW * count + pad * 2, p.y + h), kGrey, S(kCtrlR));
    int result = current;
    for (int i = 0; i < count; i++) {
        ImVec2 a(p.x + pad + itemW * i, p.y + pad);
        ImGui::SetCursorScreenPos(a);
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("seg", ImVec2(itemW, h - pad * 2))) result = i;
        bool hover = ImGui::IsItemHovered();
        ImGui::PopID();
        if (i == current)
            dl->AddRectFilled(a, ImVec2(a.x + itemW, a.y + h - pad * 2), kPine, S(kCtrlR - 1));
        else if (hover)
            dl->AddRectFilled(a, ImVec2(a.x + itemW, a.y + h - pad * 2), mix(kGrey, kInkSoft, 0.1f), S(kCtrlR - 1));
        ImGui::PushFont(g_bodyBold);
        ImVec2 ts = ImGui::CalcTextSize(items[i]);
        dl->AddText(ImVec2(a.x + (itemW - ts.x) * 0.5f, a.y + (h - pad * 2 - ts.y) * 0.5f),
                    i == current ? kPineText : kInk, items[i]);
        ImGui::PopFont();
    }
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h));
    ImGui::Dummy(ImVec2(itemW * count + pad * 2, S(4)));
    ImGui::PopID();
    return result;
}

// ------------------------------------------------------------------ app state
enum class Page { kHome, kFoveation, kView, kEffects, kPacing, kPtt, kOverlay, kKeys, kThumb, kTips, kAbout, kEye };

struct App {
    Page page = Page::kHome;
    Config cfg;
    const char* help = nullptr;      // help of the control under the mouse (shown next frame)
    const char* helpNext = nullptr;
    uint64_t iniTime = 0;  // settingsTime() after our last read or write
    bool eyeSaved = true;  // the last write to eye-tracking.ini worked
    bool pending = false;  // edits not yet written
    double lastWrite = 0;
    LayerReg reg;
    InstallState inst;
    bool deleteSelf = false;  // uninstalled from the installed copy: its exe goes when the app closes
    bool dcs = false;
    std::string playing;      // the game of [games] that runs now, as shown; empty: none
    unsigned playingCan = 0;  // its features
    LogState log;
    double lastPoll = -10;
    // Pacing page: the layer's live numbers ([pacing] live), from shared memory.
    HANDLE pacingMap = nullptr;
    const PacingShared* pacingView = nullptr;
    double pacingTried = -10;

    // Push-to-talk: the layer's live controller events, and the DCS they come from.
    const PttShared* ptt = nullptr;
    DWORD pttPid = 0;
    HANDLE pttProc = nullptr;
    bool pttAlive = false, pttKeyFreed = false;

    // Mask preview.
    ID3D11Device* device = nullptr;
    ComPtr<ID3D11Texture2D> previewTex;
    ComPtr<ID3D11ShaderResourceView> previewSrv;
    int previewW = 0, previewH = 0;
    std::string previewKey;
    float share[2][3] = {};
};

// The feature a page is for; 0: it is for any game.
unsigned featureOf(Page p) {
    switch (p) {
        case Page::kView: return kCanFov;
        case Page::kFoveation:
        case Page::kEye: return kCanGeometry;
        case Page::kEffects: return kCanEffects;
        case Page::kPacing: return kCanPacing;
        case Page::kPtt: return kCanPushToTalk;
        case Page::kOverlay: return kCanOverlay;
        case Page::kKeys: return kCanKeyboard;
        case Page::kThumb: return kCanThumbstick;
        default: return 0;
    }
}

// Does the game that runs now have what the page is for? With none running, every page counts.
bool inThisGame(const App& a, Page p) { return a.playing.empty() || !featureOf(p) || (a.playingCan & featureOf(p)); }

// The page's settings do something: the layer is on, and the game that runs has them.
bool pageOn(const App& a) { return a.reg.found && a.reg.enabled && inThisGame(a, a.page); }

double now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void loadFromDisk(App& a) {
    dropObsoleteKeys();
    a.cfg = loadConfig();
    a.iniTime = settingsTime();
    a.pending = false;
}

// Writes the keys this app edits. Only keys whose value differs from the
// file are rewritten, so the user's layout and comments stay.
void writeIni(App& a) {
    Config disk = loadConfig();
    const Config& c = a.cfg;
    if (c.vrs != disk.vrs) writeKey(L"bitxr", L"vrs", c.vrs ? "1" : "0");
    if (c.vrsDebug != disk.vrsDebug) writeKey(L"bitxr", L"vrs_debug", c.vrsDebug ? "1" : "0");
    const wchar_t* sec = L"mask.binocular";
    auto put = [&](const wchar_t* key, float v, float old, const char* f) {
        if (std::fabs(v - old) > 1e-4f) writeKey(sec, key, fmt(f, v));
    };
    put(L"inner_deg", c.vrsInner, disk.vrsInner, "%.0f");
    put(L"outer_deg", c.vrsOuter, disk.vrsOuter, "%.0f");
    put(L"edge_deg", c.vrsEdge, disk.vrsEdge, "%.0f");
    put(L"center_y_deg", c.vrsCenterY, disk.vrsCenterY, "%.0f");
    put(L"center_x_deg", c.vrsCenterX, disk.vrsCenterX, "%.0f");
    put(L"near", c.vrsNear, disk.vrsNear, "%.2f");
    if (c.vrsMid != disk.vrsMid) writeKey(sec, L"mid_rate", toString(c.vrsMid));
    if (c.vrsFar != disk.vrsFar) writeKey(sec, L"far_rate", toString(c.vrsFar));
    if (c.ssaoFoveate != disk.ssaoFoveate) writeKey(L"effects", L"ssao_foveate", c.ssaoFoveate ? "1" : "0");
    if (c.ssaoOff != disk.ssaoOff) writeKey(L"effects", L"ssao_off", c.ssaoOff ? "1" : "0");
    if (c.xFoveate != disk.xFoveate) writeKey(L"effects", L"water_foveate", c.xFoveate ? "1" : "0");
    if (c.xOff != disk.xOff) writeKey(L"effects", L"water_off", c.xOff ? "1" : "0");
    if (c.ssaoShowBorder != disk.ssaoShowBorder) writeKey(L"effects", L"show_border", c.ssaoShowBorder ? "1" : "0");
    if (c.adaptive != disk.adaptive) writeKey(L"effects", L"adaptive", c.adaptive ? "1" : "0");
    if (c.adaptiveSsaoOff != disk.adaptiveSsaoOff)
        writeKey(L"effects", L"adaptive_ssao_off", c.adaptiveSsaoOff ? "1" : "0");
    if (c.fovOn != disk.fovOn) writeKey(L"fov", L"on", c.fovOn ? "1" : "0");
    for (int e = 0; e < 2; e++)
        for (int k = 0; k < 4; k++)
            if (std::fabs(c.fovEdge[e][k] - disk.fovEdge[e][k]) > 1e-4f) {
                const std::string key = std::string(e ? "right_eye_" : "left_eye_") + fov::kEdgeName[k];
                writeKey(L"fov", std::wstring(key.begin(), key.end()).c_str(), fmt("%g", c.fovEdge[e][k]));
            }
    {
        const float now[5] = {c.fovH, c.fovOverlap, c.fovV, c.fovOffH, c.fovOffV};
        const float was[5] = {disk.fovH, disk.fovOverlap, disk.fovV, disk.fovOffH, disk.fovOffV};
        static const wchar_t* keys[5] = {L"horizontal", L"overlap", L"vertical", L"offset_horizontal", L"offset_vertical"};
        for (int i = 0; i < 5; i++)
            if (std::fabs(now[i] - was[i]) > 1e-4f) writeKey(L"fov", keys[i], fmt("%g", now[i]));
    }
    if (std::fabs(c.fovSmear - disk.fovSmear) > 1e-4f) writeKey(L"fov", L"fade_deg", fmt("%g", c.fovSmear));
    if (std::fabs(c.fovSmearBlur - disk.fovSmearBlur) > 1e-4f) writeKey(L"fov", L"smear_blur", fmt("%g", c.fovSmearBlur));
    if (c.fovSmearColour != disk.fovSmearColour) writeKey(L"fov", L"smear_colour", c.fovSmearColour ? "1" : "0");
    if (c.fovLine != disk.fovLine) writeKey(L"fov", L"edge_line", c.fovLine ? "1" : "0");
    if (c.fovNoseFix != disk.fovNoseFix) writeKey(L"fov", L"nose_fix", c.fovNoseFix ? "1" : "0");
    if (c.fovSmearNarrow != disk.fovSmearNarrow) writeKey(L"fov", L"smear_narrow", c.fovSmearNarrow ? "1" : "0");
    if (std::fabs(c.fovSmearBlurEnd - disk.fovSmearBlurEnd) > 1e-4f)
        writeKey(L"fov", L"smear_blur_end", fmt("%g", c.fovSmearBlurEnd));
    if (std::fabs(c.fovSmearInside - disk.fovSmearInside) > 1e-4f)
        writeKey(L"fov", L"smear_inside_px", fmt("%g", c.fovSmearInside));
    if (c.panelShow != disk.panelShow) writeKey(L"panel", L"show", c.panelShow ? "1" : "0");
    if (c.panelMemory != disk.panelMemory) writeKey(L"panel", L"memory", c.panelMemory ? "1" : "0");
    if (std::fabs(c.panelXDeg - disk.panelXDeg) > 1e-4f) writeKey(L"panel", L"x_deg", fmt("%.0f", c.panelXDeg));
    if (std::fabs(c.panelYDeg - disk.panelYDeg) > 1e-4f) writeKey(L"panel", L"y_deg", fmt("%.0f", c.panelYDeg));
    if (std::fabs(c.panelScale - disk.panelScale) > 1e-4f) writeKey(L"panel", L"size", fmt("%.2f", c.panelScale));
    if (c.pacingOn != disk.pacingOn) writeKey(L"pacing", L"on", c.pacingOn ? "1" : "0");
    if (c.pacingLive != disk.pacingLive) writeKey(L"pacing", L"live", c.pacingLive ? "1" : "0");
    if (c.pacingRecord != disk.pacingRecord) writeKey(L"pacing", L"record", c.pacingRecord ? "1" : "0");
    if (c.pacingTrace != disk.pacingTrace) writeKey(L"pacing", L"trace", c.pacingTrace ? "1" : "0");
    if (c.pacingReturnNow != disk.pacingReturnNow)
        writeKey(L"pacing", L"return_immediately", c.pacingReturnNow ? "1" : "0");
    if (std::fabs(c.pacingMaxWaitMs - disk.pacingMaxWaitMs) > 1e-4f)
        writeKey(L"pacing", L"max_wait_ms", fmt("%.1f", c.pacingMaxWaitMs));
    if (c.pacingMaxWaitAuto != disk.pacingMaxWaitAuto)
        writeKey(L"pacing", L"max_wait_auto", c.pacingMaxWaitAuto ? "1" : "0");
    {
        // A new keyboard.ini gets every key, set or not: in one that names only
        // some, the others have the defaults of 0.8.0 (hotkeys.h).
        bool changed = false;
        for (int i = 0; i < kKeyActions; i++) changed = changed || !(c.hotkeys[i] == disk.hotkeys[i]);
        const bool all = changed && GetFileAttributesW(keysConfigPath().c_str()) == INVALID_FILE_ATTRIBUTES;
        for (int i = 0; i < kKeyActions; i++)
            if (all || !(c.hotkeys[i] == disk.hotkeys[i])) writeHotkey(kHotkeyIni[i], toString(c.hotkeys[i]));
    }
    {
        const auto want = eyeSettingsKeys(c.eye), have = eyeSettingsKeys(disk.eye);
        a.eyeSaved = true;
        for (size_t i = 0; i < want.size(); i++)
            if (want[i] != have[i]) a.eyeSaved = writeEyeKey(widen(want[i].first).c_str(), want[i].second) && a.eyeSaved;
    }
    if (c.tilt.dampeningMs != disk.tilt.dampeningMs)
        writeKey(L"tilt", L"dampening_ms", fmt("%.0f", c.tilt.dampeningMs));
    if (c.tilt.rangeDeg != disk.tilt.rangeDeg) writeKey(L"tilt", L"range_deg", fmt("%.0f", c.tilt.rangeDeg));
    if (c.tilt.triggerFires != disk.tilt.triggerFires) writeKey(L"tilt", L"right_trigger_fires", c.tilt.triggerFires ? "1" : "0");
    for (int h = 0; h < 2; h++) {
        if (c.tilt.on[h] != disk.tilt.on[h])
            writeKey(L"tilt", h ? L"right" : L"left", c.tilt.on[h] ? "1" : "0");
        if (c.tilt.deadZonePct[h] != disk.tilt.deadZonePct[h])
            writeKey(L"tilt", h ? L"right_dead_zone_percent" : L"left_dead_zone_percent", fmt("%.0f", c.tilt.deadZonePct[h]));
        if (c.tilt.switchButton[h] != disk.tilt.switchButton[h])
            writeKey(L"tilt", h ? L"right_switch_button" : L"left_switch_button", c.tilt.switchButton[h].c_str());
        if (c.tilt.centerForwardDeg[h] != disk.tilt.centerForwardDeg[h])
            writeKey(L"tilt", h ? L"right_center_forward_deg" : L"left_center_forward_deg", fmt("%.0f", c.tilt.centerForwardDeg[h]));
        if (c.tilt.centerRightDeg[h] != disk.tilt.centerRightDeg[h])
            writeKey(L"tilt", h ? L"right_center_right_deg" : L"left_center_right_deg", fmt("%.0f", c.tilt.centerRightDeg[h]));
    }
    if (c.ptt != disk.ptt) writePttKey(L"ptt", L"enabled", c.ptt ? "1" : "0");
    if (c.pttKey != disk.pttKey) writePttKey(L"ptt", L"key", c.pttKey.c_str());
    for (auto& [name, on] : c.pttAircraft) {
        auto was = disk.pttAircraft.find(name);
        if (was == disk.pttAircraft.end() ? on : was->second != on)
            writePttKey(L"ptt.aircraft", widen(name).c_str(), on ? "1" : "0");
    }
    a.iniTime = settingsTime();
    a.pending = false;
    a.lastWrite = now();
}

// The mask's shape as BitXR ships it (Config's defaults).
void resetMask(Config& c) {
    const Config d;
    c.vrsInner = d.vrsInner;
    c.vrsOuter = d.vrsOuter;
    c.vrsEdge = d.vrsEdge;
    c.vrsMid = d.vrsMid;
    c.vrsFar = d.vrsFar;
    c.vrsCenterY = d.vrsCenterY;
    c.vrsCenterX = d.vrsCenterX;
    c.vrsNear = d.vrsNear;
}

bool isDefaultMask(const Config& c) {
    Config d = c;
    resetMask(d);
    auto eq = [](float a, float b) { return std::fabs(a - b) < 1e-3f; };
    return eq(c.vrsInner, d.vrsInner) && eq(c.vrsOuter, d.vrsOuter) && eq(c.vrsEdge, d.vrsEdge) && c.vrsMid == d.vrsMid && c.vrsFar == d.vrsFar &&
           eq(c.vrsCenterX, d.vrsCenterX) && eq(c.vrsCenterY, d.vrsCenterY) && eq(c.vrsNear, d.vrsNear);
}

void poll(App& a) {
    double t = now();
    // The headset setup: take what was changed on its panel, and show it what the page has.
    if (vrsetup::takeEdits(a.cfg)) a.pending = true;
    if (vrsetup::takeFinished() && !a.cfg.fovOn) a.cfg.fovOn = true, a.pending = true;
    // Who sets a controller up wants to use it. With one of the two on already, the other is off on purpose.
    if (vrsetup::takeSawControllers() && !a.cfg.tilt.on[0] && !a.cfg.tilt.on[1]) a.cfg.tilt.on[0] = a.cfg.tilt.on[1] = true, a.pending = true;
    if (vrsetup::running()) vrsetup::setEdges(a.cfg);
    // Throttled live writes: at most ~6 per second while dragging.
    if (a.pending && (t - a.lastWrite > 0.16 || !ImGui::IsMouseDown(0))) writeIni(a);
    if (t - a.lastPoll < 1.0) return;
    a.lastPoll = t;
    uint64_t ft = settingsTime();
    if (ft != a.iniTime && !a.pending) {
        loadFromDisk(a);
    }
    LayerReg reg = readLayerReg();
    if (reg.found != a.reg.found || reg.valueName != a.reg.valueName || (msiInstalled() || reg.pc) != a.inst.msi)
        a.inst = checkInstall(reg);
    a.reg = reg;
    a.dcs = dcsRunning();
    a.playing = runningGame(a.cfg, a.playingCan);
    a.log = readLog();
}

// ------------------------------------------------------------------ preview
void updatePreview(App& a) {
    int eyeW = a.log.eyeW > 0 ? a.log.eyeW : 2560, eyeH = a.log.eyeH > 0 ? a.log.eyeH : 2516;
    MaskGeometry geo;
    // Quest 3 through Virtual Desktop, from a real log, until this machine's log has them.
    const float q3[2][4] = {{-1.147f, 0.699f, 0.744f, -1.100f}, {-0.699f, 1.147f, 0.744f, -1.100f}};
    const float(*tan)[4] = a.log.haveTan ? a.log.tan : q3;
    memcpy(geo.tan, tan, sizeof(geo.tan));
    geo.ipd = a.log.haveTan ? a.log.ipd : 0.063f;
    const Config& c = a.cfg;
    char key[384];
    snprintf(key, sizeof(key), "%d %d %d %.3f %.3f %.3f %d %d %.3f %.3f %.4f %f %f %f %f %f %f %f %f %f", eyeW, eyeH,
             (int)c.vrs, c.vrsInner, c.vrsOuter, c.vrsEdge, (int)c.vrsMid, (int)c.vrsFar, c.vrsCenterX, c.vrsCenterY, c.vrsNear,
             geo.ipd, geo.tan[0][0], geo.tan[0][1], geo.tan[0][2], geo.tan[0][3], geo.tan[1][0], geo.tan[1][1], geo.tan[1][2],
             geo.tan[1][3]);
    if (key == a.previewKey && a.previewSrv) return;
    a.previewKey = key;
    int w = eyeW * 2, h = eyeH;
    int tw = (w + kTile - 1) / kTile, th = (h + kTile - 1) / kTile;
    std::vector<uint8_t> px;
    buildMask(c, geo, px, tw, th, w, h, kMaskPair);
    int split = (eyeW + kTile - 1) / kTile;
    for (int e = 0; e < 2; e++) {
        double n[3] = {}, total = 0;
        for (int y = 0; y < th; y++)
            for (int x = e ? split : 0; x < (e ? tw : split); x++) {
                uint8_t r = px[(size_t)y * tw + x];
                n[r == k1x1 ? 0 : (r == k2x1 || r == k1x2) ? 1 : 2]++;
                total++;
            }
        for (int i = 0; i < 3; i++) a.share[e][i] = total ? float(100 * n[i] / total) : 0;
    }
    std::vector<uint32_t> rgba((size_t)tw * th);
    for (size_t i = 0; i < px.size(); i++) {
        ImU32 col = kRateColour[px[i] < 7 ? px[i] : 6];
        int x = int(i % tw);
        if (x == split - 1 || x == split) col = kCard;  // gap between the eyes
        rgba[i] = col;  // ImU32 is ABGR = RGBA bytes in memory
    }
    if (!a.previewTex || a.previewW != tw || a.previewH != th) {
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = tw;
        d.Height = th;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        a.previewTex.Reset();
        a.previewSrv.Reset();
        if (FAILED(a.device->CreateTexture2D(&d, nullptr, &a.previewTex))) return;
        a.device->CreateShaderResourceView(a.previewTex.Get(), nullptr, &a.previewSrv);
        a.previewW = tw;
        a.previewH = th;
    }
    ComPtr<ID3D11DeviceContext> ctx;
    a.device->GetImmediateContext(&ctx);
    ctx->UpdateSubresource(a.previewTex.Get(), 0, nullptr, rgba.data(), tw * 4, 0);
}

// ------------------------------------------------------------------ install
#ifndef BITXR_MSI
enum InstallMode { kInstall, kUpdate, kFinish };

void showError(const wchar_t* what, const std::string& err) {
    MessageBoxW(GetActiveWindow(), (std::wstring(what) + L"\n\n" + widen(err)).c_str(), L"BitXR", MB_ICONERROR);
}

void runInstall(App& a, InstallMode mode) {
    std::string err = installLayer();
    if (err.empty()) loadFromDisk(a);  // install may have updated bitxr.ini
    a.reg = readLayerReg();
    a.inst = checkInstall(a.reg);
    if (!err.empty())
        showError(mode == kInstall ? L"Couldn't install BitXR." : mode == kUpdate ? L"Couldn't update BitXR." : L"Couldn't finish installing BitXR.", err);
    else if (mode == kInstall)
        loadFromDisk(a);  // the settings file may be new
}

bool confirmUninstall(HWND owner) {
    return MessageBoxW(owner,
                       L"Uninstall BitXR?\n\nDCS will start without the layer. Your settings file stays, in case you "
                       L"install BitXR again.",
                       L"BitXR", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
}

void runUninstall(App& a) {
    if (!confirmUninstall(GetActiveWindow())) return;
    bool selfDelete = false;
    std::string err = uninstallLayer(&selfDelete);
    a.reg = readLayerReg();
    a.inst = checkInstall(a.reg);
    if (!err.empty())
        showError(L"Couldn't uninstall BitXR.", err);
    else if (selfDelete)
        a.deleteSelf = true;  // from the installed copy, the app stays open; its own file goes when it closes, unless BitXR is installed again by then
}
#endif

// ------------------------------------------------------------------ pages
void pageHome(App& a, float width) {
    CardScope c = beginCard(width);
    float inner = width - 2 * padX();
    ImGui::PushFont(g_title);
    ImGui::TextUnformatted("BitXR");
    ImGui::PopFont();
    softText("BitXR is an OpenXR layer that adds soft foveated rendering to DCS in VR. It shades the centre of your view "
             "in full detail and, moving outward, shades the scene, the water and screen space ambient occlusion (SSAO, when enabled in DCS) in "
             "progressively larger blocks of pixels using Variable Rate Shading (VRS). Unlike Quad Views, it never "
             "lowers the resolution, so outlines stay sharp everywhere, and only textures and shading soften toward the "
             "periphery. Think of it as MSAA in reverse: MSAA x4 checks edges four times per shaded pixel, while VRS x4 "
             "shades once for four pixels.");
    ImGui::Dummy(ImVec2(0, S(4)));
    softText("BitXR saves 5 to 10% of GPU load, or up to 20% when SSAO is enabled in DCS, for a flight with fewer "
             "stutters, or room for a higher resolution or better graphics settings.");
    divider(inner);
    ImGui::Dummy(ImVec2(0, S(2)));
    if (kMsiBuild || a.inst.msi) {
        // The MSI installs, updates and uninstalls; the app only says so.
        char title[96];
        const char* desc;
        if (!kMsiBuild) {
            const std::string& iv = a.inst.installedVersion;
            snprintf(title, sizeof(title), iv.empty() ? "Installed by the MSI installer" : "Version %s is installed by the MSI installer", iv.c_str());
            desc = "To install, update or uninstall BitXR with this app, first uninstall that version in Windows Settings, "
                   "Apps, Installed apps. Your settings stay.";
        } else if (!a.reg.found) {
            snprintf(title, sizeof(title), "Not installed");
            desc = "Run the BitXR MSI installer to install the layer and this app.";
        } else {
            const std::string& iv = a.inst.installedVersion;
            snprintf(title, sizeof(title), iv.empty() ? "Installed" : "Installed, version %s", iv.c_str());
            desc = "Installed by the BitXR MSI installer. To update, run a newer MSI installer. To uninstall, use Windows' "
                   "Apps & features.";
        }
        buttonRow("##manage", title, desc, nullptr, 0, false, inner);
    }
#ifndef BITXR_MSI
    else if (!a.reg.found) {
        const RowButton install[] = {{"Install", true}};
        const char* desc = !a.inst.canInstall ? "This build of the app doesn't include the layer."
                           : a.dcs            ? "Close DCS first."
                                              : "Copies the layer to your user folder, registers it with OpenXR and adds "
                                                "BitXR to the Start menu. No admin rights needed.";
        if (buttonRow("##install", "Install the BitXR OpenXR layer", desc, install, 1, a.inst.canInstall && !a.dcs,
                      inner) == 0)
            runInstall(a, kInstall);
    } else {
        const bool update = a.inst.updateAvailable, finish = !update && a.inst.incomplete && a.inst.canInstall;
        const RowButton buttons[] = {{update ? "Update" : "Finish", true}, {"Uninstall", false}};
        const std::string& iv = a.inst.installedVersion;
        char title[96], desc[256];
        if (update && a.inst.legacy) {
            snprintf(title, sizeof(title), "Update from oxring");
            snprintf(desc, sizeof(desc),
                     "oxring is now called BitXR. Update replaces the installed oxring %s with BitXR %s and keeps "
                     "your settings.",
                     iv.c_str(), BITXR_VERSION);
        } else if (update && a.inst.newer) {
            snprintf(title, sizeof(title), "Install the newer layer");
            snprintf(desc, sizeof(desc),
                     "This app has BitXR %s; the installed layer is %s. Update replaces it and keeps your settings.",
                     BITXR_VERSION, iv.c_str());
        } else if (update) {
            snprintf(title, sizeof(title), "Install this build of the layer");
            snprintf(desc, sizeof(desc), "This app has a different build of the layer. Update replaces it and keeps "
                                         "your settings.");
        } else if (finish) {
            snprintf(title, sizeof(title), "Finish installing");
            snprintf(desc, sizeof(desc), "Adds the settings app to the Start menu and to Apps & features.");
        } else {
            snprintf(title, sizeof(title), iv.empty() ? "Installed" : "Installed, version %s", iv.c_str());
            snprintf(desc, sizeof(desc), "The installed layer is up to date.");
        }
        if (a.dcs) snprintf(desc, sizeof(desc), "Close DCS first to update or uninstall the layer.");
        const bool two = update || finish;
        int b = buttonRow("##manage", title, desc, two ? buttons : buttons + 1, two ? 2 : 1, !a.dcs, inner);
        if (b == 0 && two) runInstall(a, update ? kUpdate : kFinish);
        else if (b >= 0) runUninstall(a);
    }
#endif
    divider(inner);
    ImGui::Dummy(ImVec2(0, S(2)));
    {
        // A row like the others: bold title, soft description, badges on the right.
        char line[200];
        if (a.dcs && a.log.fresh && a.log.attached && !a.log.stats.empty())
            snprintf(line, sizeof(line), "Active in %s: %dx%d per eye, %.0f fps, geometry foveation %s.",
                     a.log.app.c_str(), a.log.eyeW, a.log.eyeH, a.log.fps, a.log.vrsOn ? "on" : "off");
        else if (a.dcs)
            snprintf(line, sizeof(line), "%s",
                     a.reg.enabled ? "DCS is running. The layer's status shows here once you're in the cockpit. If you "
                                     "only just enabled the layer, restart DCS."
                                   : "DCS is running without the BitXR layer.");
        else
            snprintf(line, sizeof(line), "%s",
                     !a.reg.found    ? (kMsiBuild ? "The BitXR OpenXR layer isn't installed yet. Run the BitXR MSI installer."
                                                  : "The BitXR OpenXR layer isn't installed yet. Install it above.")
                     : a.reg.enabled ? "The layer is enabled. DCS loads it the next time it starts."
                                     : "The layer is disabled. DCS will start without it.");
        const char* b1 = !a.reg.found ? "LAYER NOT INSTALLED" : a.reg.enabled ? "LAYER ENABLED" : "LAYER DISABLED";
        const char* b2 = !a.dcs ? "DCS NOT RUNNING" : (a.log.fresh && a.log.attached) ? "ACTIVE IN DCS" : "DCS RUNNING";
        // Each badge keeps the width of its longest state, and is lit (like the
        // Reset button) when on: layer enabled, DCS running.
        float w1 = std::max({badgeWidth("LAYER NOT INSTALLED"), badgeWidth("LAYER ENABLED"), badgeWidth("LAYER DISABLED")});
        float w2 = std::max({badgeWidth("DCS NOT RUNNING"), badgeWidth("ACTIVE IN DCS"), badgeWidth("DCS RUNNING")});
        ImVec2 start = ImGui::GetCursorScreenPos();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner - w1 - w2 - S(32));
        ImGui::PushFont(g_bodyBold);
        ImGui::TextUnformatted("Status");
        ImGui::PopFont();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kInkSoft));
        ImGui::TextUnformatted(line);
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
        const ImU32 white = rgb(255, 255, 255);
        float x = start.x + inner - w2;
        badge(ImVec2(x, start.y + S(2)), b2, a.dcs ? kPeach : kGrey, a.dcs ? white : kGreyText, w2);
        x -= w1 + S(8);
        badge(ImVec2(x, start.y + S(2)), b1, a.reg.enabled ? kPeach : kGrey, a.reg.enabled ? white : kGreyText, w1);
    }
    if (a.reg.found) {
        divider(inner);
        ImGui::Dummy(ImVec2(0, S(2)));
        if (switchRow("##layer", "Enable the BitXR OpenXR layer",
                      a.reg.pc ? "DCS loads OpenXR layers when it starts, so this takes effect the next time DCS starts. "
                                 "Windows will ask for your permission."
                               : "DCS loads OpenXR layers when it starts, so this takes effect the next time DCS starts.",
                      a.reg.enabled, true, inner)) {
            if (setLayerEnabled(a.reg, !a.reg.enabled)) a.reg = readLayerReg();
        }
    }
    endCard(c);

    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + padX());
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width - 2 * padX());
    softText("Needs an NVIDIA RTX 20 series card or newer.");
    ImGui::PopTextWrapPos();
}

void pageTips(App&, float width) {
    CardScope c = beginCard(width);
    ImGui::PushFont(g_title);
    ImGui::TextUnformatted("Tips");
    ImGui::PopFont();
    softText("Ways to get more fps in DCS.");
    divider(width - 2 * padX());
    ImGui::Dummy(ImVec2(0, S(2)));
    ImGui::PushFont(g_bodyBold);
    ImGui::TextUnformatted("Turn off aircraft lights you don't need");
    ImGui::PopFont();
    softText("Aircraft lights put a surprisingly heavy load on the graphics card, even in daylight, when you can barely see "
             "them. This includes the cockpit flood lights, navigation lights, recognition lights and landing lights of your "
             "own and nearby aircraft, and every light that's on adds to the load. In the P-51, the cockpit flood lights "
             "alone used about 8% of the GPU. A single Bf 109 parked alongside with its navigation lights on used about 4%.");
    ImGui::Dummy(ImVec2(0, S(4)));
    softText("To check this yourself, turn on the overlay and watch \"Aircraft lights GPU load\" as you switch your lights on "
             "and off.");
    ImGui::Dummy(ImVec2(0, S(4)));
    softText("This reading has only been tested with a subset of WWII warbirds. In other aircraft, it may show 0% even when "
             "the lights are using the GPU. If you see that, please tell us on GitHub.");
    endCard(c);
}

void pageAbout(App&, float width) {
    CardScope c = beginCard(width);
    float inner = width - 2 * padX();
    ImGui::PushFont(g_title);
    ImGui::TextUnformatted("About");
    ImGui::PopFont();
    softText("BitXR is a free, open-source OpenXR layer by Nir Aides, a DCS pilot, for DCS pilots in VR. It started as "
             "an experiment to see how much GPU time foveated shading could save without lowering the resolution, and "
             "it turned into a tool I fly with.");
    ImGui::Dummy(ImVec2(0, S(4)));
    if (button("##github", "BitXR on GitHub", ImGui::GetCursorScreenPos(), true, false))
        ShellExecuteW(nullptr, L"open", L"https://github.com/nir/bitxr", nullptr, nullptr, SW_SHOWNORMAL);
    ImGui::Dummy(ImVec2(0, S(6)));
    divider(inner);
    ImGui::Dummy(ImVec2(0, S(2)));
    ImGui::PushFont(g_bodyBold);
    ImGui::TextUnformatted("Fly with us");
    ImGui::PopFont();
    softText("If you enjoy WWII aviation, come join us on 4AA Project Overlord, a historically accurate server that "
             "recreates the air war over Normandy in June and July 1944. Expect authentic aircraft, real missions, a "
             "welcoming community and busy evenings.");
    ImGui::Dummy(ImVec2(0, S(4)));
    if (button("##discord", "Join our Discord", ImGui::GetCursorScreenPos(), true, true))
        ShellExecuteW(nullptr, L"open", L"https://discord.com/invite/4aa", nullptr, nullptr, SW_SHOWNORMAL);
    ImGui::Dummy(ImVec2(0, S(6)));
    softText("4AA and its Discord are not connected with BitXR. For help with the app, use its GitHub page above.");
    divider(inner);
    ImGui::Dummy(ImVec2(0, S(2)));
    ImGui::PushFont(g_bodyBold);
    ImGui::TextUnformatted("Credits");
    ImGui::PopFont();
    softText("Built with Claude, Dear ImGui, MinHook, NVIDIA NVAPI and the Khronos OpenXR headers. BitXR is not affiliated with "
             "Eagle Dynamics or NVIDIA.");
    endCard(c);
}

// A box that floats over the middle of a greyed-out page, to say what to do.
// It is drawn only (no item), so it takes no clicks.
void noticeBox(const char* title, const char* line) {
    ImGui::PushFont(g_bodyBold);
    ImVec2 ts = ImGui::CalcTextSize(title);
    ImGui::PopFont();
    ImVec2 ls = ImGui::CalcTextSize(line);
    const float padx = S(28), pady = S(20), gap = S(6);
    ImVec2 size(std::max(ts.x, ls.x) + 2 * padx, ts.y + gap + ls.y + 2 * pady);
    ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
    ImVec2 p0(wp.x + (ws.x - size.x) * 0.5f, wp.y + (ws.y - size.y) * 0.45f), p1(p0.x + size.x, p0.y + size.y);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(p0.x + S(1), p0.y + S(3)), ImVec2(p1.x + S(1), p1.y + S(3)), shadow(), S(kCardR));
    dl->AddRectFilled(p0, p1, kCard, S(kCardR));
    dl->AddRect(p0, p1, kOrange, S(kCardR), 0, S(1.5f));
    ImGui::PushFont(g_bodyBold);
    dl->AddText(ImVec2(p0.x + (size.x - ts.x) * 0.5f, p0.y + pady), kInk, title);
    ImGui::PopFont();
    dl->AddText(ImVec2(p0.x + (size.x - ls.x) * 0.5f, p0.y + pady + ts.y + gap), kInkSoft, line);
}

// With the OpenXR layer not installed or disabled, the Geometry and Effects switches do nothing in DCS,
// so they are greyed out.
// The same for a page that the running game doesn't have.
void layerNotice(const App& a) {
    if (a.reg.found && a.reg.enabled) {
        if (inThisGame(a, a.page)) return;
        std::string title;
        for (const FeatureName& f : kFeatureNames)
            if (f.feature == featureOf(a.page)) title = f.name;
        title[0] = (char)toupper((unsigned char)title[0]);
        title += featureOf(a.page) & kDcsOnly ? " works only in DCS" : " isn't available in " + a.playing;
        noticeBox(title.c_str(), (a.playing + " is running. Close it to use this page.").c_str());
        return;
    }
    noticeBox(a.reg.found ? "The BitXR OpenXR layer is disabled" : "The BitXR OpenXR layer isn't installed",
              a.reg.found   ? "Enable it on Home to use these settings."
              : kMsiBuild   ? "Run the BitXR MSI installer to use these settings."
                            : "Install it on Home to use these settings.");
}

// One compact row: label on the left, slider on the right. Its help shows in
// the help line above the sliders while the mouse is on the row.
bool sliderRow(App& a, const char* title, const char* help, const char* id, float* v, float lo, float hi,
               const char* f, float inner, bool enabled = true) {
    const float labelW = S(220);
    ImGui::BeginDisabled(!enabled);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(14), S(4)));  // slimmer rows
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::AlignTextToFramePadding();
    ImGui::PushFont(g_bodyBold);
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::SetCursorScreenPos(ImVec2(p0.x + labelW, p0.y));
    const float valueW = S(64);  // the value sits right of the slider, clear of the grab
    ImGui::SetNextItemWidth(inner - labelW - valueW);
    bool ch = ImGui::SliderFloat(id, v, lo, hi, "", ImGuiSliderFlags_AlwaysClamp);
    ImGui::PopStyleVar();
    ImVec2 r0 = ImGui::GetItemRectMin(), r1 = ImGui::GetItemRectMax();
    char val[32];
    snprintf(val, sizeof(val), f, *v);
    ImVec2 vs = ImGui::CalcTextSize(val);
    ImGui::GetWindowDrawList()->AddText(ImVec2(r1.x + valueW - vs.x, r0.y + (r1.y - r0.y - vs.y) * 0.5f),
                                        enabled ? kInk : kInkSoft, val);
    ImGui::EndDisabled();
    if (ImGui::IsItemActive() || ImGui::IsMouseHoveringRect(p0, ImVec2(p0.x + inner, ImGui::GetItemRectMax().y)))
        a.helpNext = help;
    ImGui::Dummy(ImVec2(0, S(2)));
    return ch;
}

// Small "label + switch" pair, right-aligned at `right`; returns true when clicked.
// Disabled: greyed out and not clickable, the label in the soft ink.
bool labelledSwitch(const char* id, const char* label, bool on, float right, float y, bool* hovered = nullptr,
                    bool enabled = true) {
    ImGui::PushFont(enabled ? g_bodyBold : g_body);
    float tw = ImGui::CalcTextSize(label).x;
    const float sw = S(52), sh = S(28);
    ImGui::GetWindowDrawList()->AddText(ImVec2(right - sw - S(12) - tw, y + (sh - ImGui::GetFontSize()) * 0.5f),
                                        enabled ? kInk : kInkSoft, label);
    ImGui::PopFont();
    ImVec2 back = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(right - sw, y));
    bool clicked = toggle(id, on, enabled);
    ImGui::SetCursorScreenPos(back);
    if (hovered) *hovered = ImGui::IsMouseHoveringRect(ImVec2(right - sw - S(12) - tw, y), ImVec2(right, y + sh));
    return clicked;
}

void pageFoveation(App& a, float width) {
    Config& c = a.cfg;
    updatePreview(a);
    CardScope card = beginCard(width);
    float inner = width - 2 * padX();
    // Title, with the live on/off switch at the far right.
    ImVec2 t0 = ImGui::GetCursorScreenPos();
    ImGui::PushFont(g_title);
    ImGui::TextUnformatted("Geometry");
    float titleH = ImGui::GetItemRectSize().y;
    ImGui::PopFont();
    // With the OpenXR layer off (or not installed) the switches do nothing in DCS: grey them out (layerNotice
    // says what to do).
    const bool layerOn = pageOn(a);
    const char* vrsLabel = "Turn on";
    if (labelledSwitch("##vrs", vrsLabel, c.vrs, t0.x + inner, t0.y + (titleH - S(28)) * 0.5f, nullptr, layerOn)) {
        c.vrs = !c.vrs;
        writeIni(a);
    }
    softText("The geometry passes draw the 3D world: terrain, aircraft, clouds and the cockpit. BitXR shades them in "
             "larger blocks of pixels toward the periphery, so outlines stay sharp and only textures and shading soften.");
    ImGui::Dummy(ImVec2(0, S(4)));
    ImVec2 top = ImGui::GetCursorScreenPos();
    float imgW = 0, imgH = S(150);
    if (a.previewSrv) {
        float aspect = float(a.previewH) / a.previewW;
        imgH = std::min(inner * 0.66f * aspect, S(165));
        imgW = imgH / aspect;
        ImGui::GetWindowDrawList()->AddImageRounded((ImTextureID)(intptr_t)a.previewSrv.Get(), top,
                                                   ImVec2(top.x + imgW, top.y + imgH), ImVec2(0, 0), ImVec2(1, 1),
                                                   IM_COL32_WHITE, S(kCtrlR));
    }
    // Right of the picture: legend and shares at the top, "Show in VR" at the bottom.
    {
        float colX = top.x + imgW + S(22);
        ImGui::SetCursorScreenPos(ImVec2(colX, top.y));
        ImGui::BeginGroup();
        // A fixed legend in the colours of the default rates.
        struct Chip {
            ImU32 col;
            const char* name;
        } chips[] = {{kRateColour[0], "No VRS (full detail area)"},
                     {kRateColour[2], "VRS x2"},
                     {kRateColour[3], "VRS x4"},
                     {kRateColour[6], "VRS x16 (least work area)"}};
        ImDrawList* dl = ImGui::GetWindowDrawList();
        for (const Chip& ch : chips) {
            ImVec2 p = ImGui::GetCursorScreenPos();
            dl->AddRectFilled(ImVec2(p.x, p.y + S(4)), ImVec2(p.x + S(14), p.y + S(18)), ch.col, S(2));
            dl->AddText(ImVec2(p.x + S(22), p.y), kInkSoft, ch.name);
            ImGui::Dummy(ImVec2(S(150), S(24)));
        }
        ImGui::Dummy(ImVec2(0, S(4)));
        ImGui::EndGroup();
        bool hov = false;
        if (labelledSwitch("##showvr", "Show mask in headset", c.vrsDebug, top.x + inner, top.y + imgH - S(28), &hov,
                           layerOn)) {
            c.vrsDebug = !c.vrsDebug;
            writeIni(a);
        }
        if (hov)
            a.helpNext = "Show mask in headset: colors the rings in your headset like the preview, so you can see "
                         "them while you tune. Turn it off before you fly.";
    }
    ImGui::SetCursorScreenPos(ImVec2(top.x, top.y + imgH + S(10)));
    // Help line: the hovered control's help, else what the mask does. Two lines tall, so nothing jumps.
    {
        const char* text = a.help ? a.help
                                  : "The rings sit at fixed angles around your forward view, the same in both eyes, "
                                    "and widen toward your nose so nearby gauges look the same in each eye.";
        ImVec2 p = ImGui::GetCursorScreenPos();
        float lineH = ImGui::GetTextLineHeightWithSpacing();
        softText(text);
        ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + 2 * lineH + S(6)));
        ImGui::Dummy(ImVec2(0, 0));
    }
    bool ch = false;
    ch |= sliderRow(a, "Full detail",
                    "Full detail: size of the full detail area. Larger looks sharper, smaller saves more GPU time.",
                    "##inner", &c.vrsInner, 0.0f, 50.0f, "%.0f\xC2\xB0", inner, layerOn);
    if (c.vrsOuter < c.vrsInner) c.vrsOuter = c.vrsInner;
    ch |= sliderRow(a, "VRS x2",
                    "VRS x2: outer edge of the VRS x2 area. Everything beyond it is VRS x4.",
                    "##outer", &c.vrsOuter, 0.0f, 60.0f, "%.0f\xC2\xB0", inner, layerOn);
    if (c.vrsOuter < c.vrsInner) c.vrsInner = c.vrsOuter;
    if (c.vrsEdge < c.vrsOuter) c.vrsEdge = c.vrsOuter;
    ch |= sliderRow(a, "VRS x4",
                    "VRS x4: outer edge of the VRS x4 area. Everything beyond it is VRS x16, for the edges of the view "
                    "you hardly see in the headset. 90 turns VRS x16 off.",
                    "##edge", &c.vrsEdge, 0.0f, 90.0f, "%.0f\xC2\xB0", inner, layerOn);
    if (c.vrsEdge < c.vrsOuter) {
        c.vrsOuter = c.vrsEdge;
        if (c.vrsInner > c.vrsOuter) c.vrsInner = c.vrsOuter;
    }
    ch |= sliderRow(a, "Vertical offset",
                    "Vertical offset: moves the mask down (negative) or up. Most pilots look slightly down at their "
                    "instruments.",
                    "##cy", &c.vrsCenterY, -25.0f, 25.0f, "%.0f\xC2\xB0", inner, layerOn);
    ch |= sliderRow(a, "Horizontal offset",
                    "Horizontal offset: moves the mask left (negative) or right. Use it if the rings look off-centre, for "
                    "example because the facial interface sits unevenly on your face.",
                    "##cx", &c.vrsCenterX, -15.0f, 15.0f, "%.0f\xC2\xB0", inner, layerOn);
    ch |= sliderRow(a, "Instrument panel distance",
                    "Instrument panel distance: set it to how far away your instrument panel is, so it looks equally "
                    "sharp in both eyes. Lower widens the full detail area toward the nose.",
                    "##near", &c.vrsNear, 0.2f, 2.0f, "%.2f m", inner, layerOn);
    if (ch) {
        // Whole degrees, as written to the ini.
        c.vrsInner = std::round(c.vrsInner);
        c.vrsOuter = std::round(c.vrsOuter);
        c.vrsEdge = std::round(c.vrsEdge);
        c.vrsCenterY = std::round(c.vrsCenterY);
        c.vrsCenterX = std::round(c.vrsCenterX);
        a.pending = true;
    }
    {
        const char* label = "Reset to defaults";
        const ImVec2 p = ImGui::GetCursorScreenPos();
        if (button("reset", label, ImVec2(p.x + inner - buttonWidth(label), p.y + S(4)), layerOn && !isDefaultMask(c), true)) {
            resetMask(c);
            writeIni(a);
        }
        ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + S(4) + S(38)));
        ImGui::Dummy(ImVec2(0, 0));
    }
    endCard(card);
    layerNotice(a);
}

// One setting with a switch: bold title and a soft description on the left,
// the switch on the right. Returns true when the switch was clicked.
// Disabled: greyed out and not clickable, the title in the soft ink.
bool switchRow(const char* id, const char* title, const char* desc, bool on, float inner, bool enabled = true) {
    const float sw = S(52), gap = S(24);
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::BeginGroup();
    ImGui::PushFont(enabled ? g_bodyBold : g_body);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(enabled ? kInk : kInkSoft));
    ImGui::TextUnformatted(title);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::PushTextWrapPos(p0.x + inner - sw - gap - ImGui::GetWindowPos().x);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kInkSoft));
    if (*desc) ImGui::TextWrapped("%s", desc);
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    ImGui::EndGroup();
    ImVec2 end = ImGui::GetCursorScreenPos();
    end.y = std::max(end.y, p0.y + S(32));  // clear of the switch, without a description
    ImGui::SetCursorScreenPos(ImVec2(p0.x + inner - sw, p0.y + S(2)));
    bool clicked = toggle(id, on, enabled);
    ImGui::SetCursorScreenPos(end);
    ImGui::Dummy(ImVec2(0, S(4)));
    return clicked;
}

void pageEffects(App& a, float width) {
    Config& c = a.cfg;
    CardScope card = beginCard(width);
    float inner = width - 2 * padX();
    ImGui::PushFont(g_title);
    ImGui::TextUnformatted("Effects");
    ImGui::PopFont();
    softText("DCS adds some effects on top of the scene it has drawn. They take a good share of your GPU's time, and "
             "BitXR can win much of it back with little visible difference.");
    leadText(inner, "Screen space ambient occlusion (SSAO)",
             "darkens the places that less light reaches, both inside the cockpit and on the ground. It gives the whole "
             "picture depth and makes the lighting far more realistic, above all when you fly low.");
    leadText(inner, "Screen space local reflections (SSLR)", "add reflections of what is already in view. The effect is subtle.");
    leadText(inner, "Water", "is drawn separately too.");
    // With the OpenXR layer off (or not installed) these switches do nothing in DCS: grey them out (layerNotice
    // says what to do), as on the Geometry page.
    const bool layerOn = pageOn(a);
    divider(inner);
    // One switch for both effects (the ini keeps a key for each).
    const bool fov = c.ssaoFoveate || c.xFoveate;
    if (switchRow("##fxfov", "Foveate SSAO and water",
                  "Full detail at the centre of your view, softer toward the edges. Hard to tell apart from full detail "
                  "everywhere.",
                  fov, inner, layerOn)) {
        c.ssaoFoveate = c.xFoveate = !fov;
        writeIni(a);
    }
    // Adaptive, with the live state as a badge after its title: NORMAL (grey),
    // PERFORMANCE (lit, stage 1) or SSAO OFF (red, stage 2; adaptive_ssao_off,
    // ini only).
    const char* adaptiveTitle = "Adaptive";
    const ImVec2 adaptiveAt = ImGui::GetCursorScreenPos();
    const char* adaptiveDesc =
        "When your GPU can't keep up, BitXR lightens the effects until it can. SSAO turns off only as a last resort, "
        "and full quality returns as soon as there is room for it.";
    const bool adaptiveClicked = switchRow("##adaptive", adaptiveTitle, adaptiveDesc, c.adaptive, inner, layerOn);
    {
        const bool live = c.adaptive && a.dcs && a.log.fresh && a.log.attached;
        const int state = !live || !a.log.performance ? 0 : a.log.ssaoSkip ? 2 : 1;
        const char* labels[3] = {"NORMAL", "PERFORMANCE", "SSAO OFF"};
        const float bw = std::max({badgeWidth(labels[0]), badgeWidth(labels[1]), badgeWidth(labels[2])});
        ImGui::PushFont(g_bodyBold);
        const float tw = ImGui::CalcTextSize(adaptiveTitle).x;
        ImGui::PopFont();
        badge(ImVec2(adaptiveAt.x + tw + S(14), adaptiveAt.y - S(3)), labels[state],
              state == 2 ? kAlert : state == 1 ? kPeach : kGrey, state ? rgb(255, 255, 255) : kGreyText, bw);
    }
    if (adaptiveClicked) {
        c.adaptive = !c.adaptive;
        writeIni(a);
    }
    divider(inner);
    if (switchRow("##ssaooff", "Turn off SSAO",
                  "Saves the most GPU time, but the lighting looks noticeably flatter. Works like the SSAO setting in "
                  "DCS, without leaving the flight.",
                  c.ssaoOff, inner, layerOn)) {
        c.ssaoOff = !c.ssaoOff;
        writeIni(a);
    }
    divider(inner);
    if (switchRow("##ssaoborder", "Show mask in headset",
                  "Draws lines in your headset where the effects start to soften. They turn orange in performance mode "
                  "and grey while SSAO is off. Turn this off to fly.",
                  c.ssaoShowBorder, inner, layerOn)) {
        c.ssaoShowBorder = !c.ssaoShowBorder;
        writeIni(a);
    }
    endCard(card);
    layerNotice(a);
}

// ------------------------------------------------------------------ pacing
// A consistent copy of the layer's live numbers, or false (not published, or
// older than 2 s). Opens the shared block on demand, retrying once a second.
bool readPacing(App& a, PacingShared& out) {
    if (!a.pacingView) {
        if (now() - a.pacingTried < 1.0) return false;
        a.pacingTried = now();
        a.pacingMap = OpenFileMappingW(FILE_MAP_READ, FALSE, kPacingShmName);
        if (!a.pacingMap) return false;
        a.pacingView = static_cast<const PacingShared*>(MapViewOfFile(a.pacingMap, FILE_MAP_READ, 0, 0, sizeof(PacingShared)));
        if (!a.pacingView) {
            CloseHandle(a.pacingMap);
            a.pacingMap = nullptr;
            return false;
        }
    }
    for (int tries = 0; tries < 4; tries++) {
        const uint32_t s0 = a.pacingView->seq;
        if (s0 & 1) continue;
        MemoryBarrier();
        memcpy(&out, (const void*)a.pacingView, sizeof(out));
        MemoryBarrier();
        if (a.pacingView->seq == s0) return out.version == 2 && GetTickCount64() - out.updatedMs < 2000;
    }
    return false;
}

// The wait BitXR picks by itself, while frames come; < 0: unknown.
float readAutoWait() {
    static const AutoWaitShared* view = nullptr;
    static double tried = -10;
    if (!view) {
        if (now() - tried < 1.0) return -1;
        tried = now();
        HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, kAutoWaitShmName);
        if (!m) return -1;
        view = static_cast<const AutoWaitShared*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(AutoWaitShared)));
        CloseHandle(m);  // the view keeps the block alive
        if (!view) return -1;
    }
    const uint64_t at = view->updatedMs, t = GetTickCount64();
    return t < at + 2000 ? view->waitMs : -1.0f;
}

// The stats panel in the headset ([panel]).
void pageOverlay(App& a, float width) {
    Config& c = a.cfg;
    CardScope card = beginCard(width);
    float inner = width - 2 * padX();
    ImGui::PushFont(g_title);
    ImGui::TextUnformatted("Overlay");
    ImGui::PopFont();
    softText("A small panel that floats in your view in the headset. It shows your frame rate, how busy the graphics card "
             "is, frame times, and what BitXR is doing. Use it to see what BitXR saves: in flight, switch a BitXR setting "
             "off and on and compare the GPU load.");
    const bool layerOn = pageOn(a);
    divider(inner);
    if (switchRow("##panel", "Show the overlay in the headset", "", c.panelShow,
                  inner, layerOn)) {
        c.panelShow = !c.panelShow;
        writeIni(a);
    }
    auto degrees = [](float v, const char* minus, const char* plus) {
        char s[32];
        snprintf(s, sizeof(s), "%.0f\xC2\xB0%s%s", std::fabs(v), std::round(v) == 0 ? "" : " ",
                 std::round(v) == 0 ? "" : v < 0 ? minus : plus);
        return std::string(s);
    };
    float size = std::round(c.panelScale * 100);
    bool ch = false;
    ch |= sliderRow(a, "Left / right", "", "##panelx", &c.panelXDeg, -45.0f, 45.0f,
                    degrees(c.panelXDeg, "left", "right").c_str(), inner, layerOn);
    ch |= sliderRow(a, "Up / down", "", "##panely", &c.panelYDeg, -45.0f, 45.0f,
                    degrees(c.panelYDeg, "down", "up").c_str(), inner, layerOn);
    if (sliderRow(a, "Size", "", "##panelsize", &size, 50.0f, 200.0f, "%.0f%%", inner, layerOn)) {
        c.panelScale = std::round(size) / 100;
        ch = true;
    }
    if (ch) {
        c.panelXDeg = std::round(c.panelXDeg);
        c.panelYDeg = std::round(c.panelYDeg);
        a.pending = true;
    }
    divider(inner);
    if (switchRow("##panelmem", "Show memory use",
                  "See whether your PC has enough memory for your DCS settings. The overlay then shows how full your RAM "
                  "and graphics card are, and how much of each DCS uses. A nearly full graphics card is normal.",
                  c.panelMemory, inner, layerOn)) {
        c.panelMemory = !c.panelMemory;
        writeIni(a);
    }
    leadText(inner, "DCS RAM:",
             "24.4 / 31.2 GB, for example, means 24.4 GB is in RAM, out of 31.2 GB the game has asked for. A gap is "
             "normal. When the second number nears or passes the RAM in your PC, try lower DCS settings.");
    leadText(inner, "DCS GPU:",
             "10.3 / 14.9 GB means the game uses 10.3 GB of the 14.9 GB Windows lets it have on the graphics card. When "
             "the two get close, try lower textures.");
    leadText(inner, "Swapping and Evicting:",
             "memory ran short, and data is being moved out to make room: from RAM to disk, or off the graphics card. "
             "Expect stutters.");
    endCard(card);
    layerNotice(a);
}

// What most people need: what it's for, and one switch for return_immediately
// with the automatic wait. [pacing] debug=1 shows pagePacingDebug instead.
void pagePacing(App& a, float width) {
    Config& c = a.cfg;
    CardScope card = beginCard(width);
    float inner = width - 2 * padX();
    // Title, with the live on/off switch at the far right, as on the Geometry page.
    ImVec2 t0 = ImGui::GetCursorScreenPos();
    ImGui::PushFont(g_title);
    ImGui::TextUnformatted("Pacing");
    float titleH = ImGui::GetItemRectSize().y;
    ImGui::PopFont();
    const bool layerOn = pageOn(a);
    if (labelledSwitch("##pacing", "Turn on", c.pacingReturnNow, t0.x + inner, t0.y + (titleH - S(28)) * 0.5f, nullptr,
                       layerOn)) {
        c.pacingReturnNow = !c.pacingReturnNow;
        if (c.pacingReturnNow) c.pacingMaxWaitAuto = true;
        writeIni(a);
    }
    softText("DCS can stutter in VR even when the frame rate is steady. It waits for the headset's software to say when "
             "to start each frame, and that signal doesn't always come at even intervals. BitXR can time the frames "
             "itself, so that motion stays smooth. Unlike turbo modes in other software, it normally does this without "
             "adding extra latency.");
    softText("This is experimental, and has only been tested with Virtual Desktop on a Meta Quest 3. It is incompatible "
             "with turbo and pacing functions in other software, so turn those off first.");
    endCard(card);
    layerNotice(a);
}

void pagePacingDebug(App& a, float width) {
    Config& c = a.cfg;
    CardScope card = beginCard(width);
    float inner = width - 2 * padX();
    ImGui::PushFont(g_title);
    ImGui::TextUnformatted("Pacing");
    ImGui::PopFont();
    softText("Experimental. When DCS gets to start each frame, and how close each frame comes to missing the "
             "headset's refresh. Nothing about the frames changes, except with the test switch below.");
    const bool layerOn = pageOn(a);
    divider(inner);
    if (switchRow("##pacingon", "Measure frame pacing",
                  "Times every frame and writes a summary to the log every 10 seconds.", c.pacingOn, inner, layerOn)) {
        c.pacingOn = !c.pacingOn;
        writeIni(a);
    }
    divider(inner);
    if (switchRow("##pacingnow", "Return from xrWaitFrame immediately",
                  "Test only. DCS normally waits for the headset's go-ahead before it starts each frame (a call named "
                  "xrWaitFrame). With this on it starts right away, and waits at the end of the frame instead, so a "
                  "frame that takes longer has more time to be ready. The frame rate stays capped at the headset's.",
                  c.pacingReturnNow, inner, layerOn)) {
        c.pacingReturnNow = !c.pacingReturnNow;
        writeIni(a);
    }
    // Greyed out, not hidden, while the switch above is off.
    divider(inner);
    if (switchRow("##pacingauto", "Find the best wait automatically",
                  "Starting right away is smoothest, but adds about 12 ms of delay between your controls and the "
                  "picture. A short wait takes some of that back. With this on, BitXR makes the wait longer until "
                  "frames start unevenly, goes back a little, stays there, and tries again after a minute.",
                  c.pacingMaxWaitAuto, inner, layerOn && c.pacingReturnNow)) {
        c.pacingMaxWaitAuto = !c.pacingMaxWaitAuto;
        writeIni(a);
    }
    if (c.pacingReturnNow && c.pacingMaxWaitAuto) {
        // The slider follows the wait BitXR picked.
        const float autoWait = readAutoWait();
        const bool have = autoWait >= 0;
        float shown = have ? autoWait : 0.0f;
        sliderRow(a, "Wait now (automatic)", "", "##pacingautowait", &shown, 0.0f, std::max(c.pacingAutoMaxMs, 1.0f), have ? "%.1f ms" : "-", inner,
                  false);
        softText(have ? "The wait BitXR uses right now, updated while DCS runs."
                      : "Shows the wait BitXR picks once DCS is running in VR.");
    } else if (sliderRow(a, "Wait", "", "##pacingmaxwait", &c.pacingMaxWaitMs, 0.0f, 10.0f, "%.1f ms", inner,
                         layerOn && c.pacingReturnNow)) {
        c.pacingMaxWaitMs = std::round(c.pacingMaxWaitMs * 2) / 2;
        a.pending = true;
    }
    if (!(c.pacingReturnNow && c.pacingMaxWaitAuto))
        softText("0 starts each frame right away. With a longer wait, DCS can be late by up to that much and the frame "
                 "still starts on time.");
    divider(inner);
    if (switchRow("##pacingrec", "Record every frame",
                  "Every frame's timings to a pacing-<date>.csv file in the BitXR folder, for finding stutters "
                  "afterwards. About 40 MB an hour. A background thread writes the file, so DCS never waits for the "
                  "disk.",
                  c.pacingRecord, inner, layerOn && c.pacingOn)) {
        c.pacingRecord = !c.pacingRecord;
        writeIni(a);
    }
    divider(inner);
    if (switchRow("##pacingtrace", "Trace DCS's OpenXR calls",
                  "Every call DCS makes to the headset's software, with its thread and how long it took, to a "
                  "trace-<date>.csv file in the BitXR folder: 300 frames right away, then 300 every 30 seconds. A "
                  "summary goes to the log.",
                  c.pacingTrace, inner, layerOn)) {
        c.pacingTrace = !c.pacingTrace;
        writeIni(a);
    }
    divider(inner);
    if (switchRow("##pacinglive", "Show live stats",
                  "The numbers below, over the last 10 seconds, updated a few times a second while DCS runs. The layer "
                  "shares them in memory; nothing is written to disk.",
                  c.pacingLive, inner, layerOn && c.pacingOn)) {
        c.pacingLive = !c.pacingLive;
        writeIni(a);
    }
    if (c.pacingOn && c.pacingLive) {
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - S(10));  // closer to the switch's description
        PacingShared p{};
        if (!readPacing(a, p)) {
            softText(a.dcs ? "Waiting for numbers from DCS (they start once a flight is running)."
                           : "Start DCS to see live numbers.");
        } else {
            const float x0 = ImGui::GetCursorPosX(), c1 = x0 + inner * 0.52f, c2 = x0 + inner * 0.68f,
                        c3 = x0 + inner * 0.84f;
            auto row = [&](const char* label, const float v[2], float d = 0, bool head = false) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(head ? kInkSoft : kInk));
                ImGui::TextUnformatted(label);
                char b[32];
                ImGui::SameLine(c1);
                if (head) ImGui::TextUnformatted("median");
                else if (std::isfinite(v[0])) { snprintf(b, sizeof(b), "%.2f ms", v[0]); ImGui::TextUnformatted(b); }
                else ImGui::TextUnformatted("-");
                ImGui::SameLine(c2);
                if (head) ImGui::TextUnformatted("worst 5%");
                else if (std::isfinite(v[1])) { snprintf(b, sizeof(b), "%.2f ms", v[1]); ImGui::TextUnformatted(b); }
                else ImGui::TextUnformatted("-");
                ImGui::SameLine(c3);
                if (head) ImGui::TextUnformatted("dropped (median)");
                else {
                    if (std::isfinite(d)) { snprintf(b, sizeof(b), "%.2f ms", d); ImGui::TextUnformatted(b); }
                    else ImGui::TextUnformatted("-");
                }
                ImGui::PopStyleColor();
            };
            const float none[2] = {0, 0};
            row("", none, 0, true);
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kInk));
                ImGui::TextUnformatted("Frames per second");
                char b[32];
                ImGui::SameLine(c1);
                snprintf(b, sizeof(b), "%.1f", std::isfinite(p.frameFps[0]) ? p.frameFps[0] : p.fps);
                ImGui::TextUnformatted(b);
                ImGui::SameLine(c2);
                if (std::isfinite(p.frameFps[1])) snprintf(b, sizeof(b), "%.1f", p.frameFps[1]);
                else snprintf(b, sizeof(b), "-");
                ImGui::TextUnformatted(b);
                ImGui::SameLine(c3);
                if (std::isfinite(p.dropFps)) snprintf(b, sizeof(b), "%.1f", p.dropFps);
                else snprintf(b, sizeof(b), "-");
                ImGui::TextUnformatted(b);
                ImGui::PopStyleColor();
            }
            if (p.maxWaitMs >= 0) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kInk));
                ImGui::TextUnformatted(c.pacingMaxWaitAuto ? "Longest wait now (automatic)" : "Longest wait now");
                ImGui::SameLine(c1);
                ImGui::Text("%.1f ms", p.maxWaitMs);
                ImGui::PopStyleColor();
            }
            row("Wait in xrWaitFrame", p.waitMs, p.dropMs[0]);
            row("Release to display", p.leadMs, p.dropMs[1]);
            row("Release to xrEndFrame", p.cpuMs, p.dropMs[2]);
            row("Release to GPU start", p.startMs, p.dropStartMs);
            row("GPU, xrBeginFrame to xrEndFrame", p.gpuMs, p.dropMs[3]);
            row("Release to GPU done", p.doneMs, p.dropMs[4]);
            row("GPU done to display", p.slackMs, p.dropMs[5]);
            {
                // Dropped frames: counts, not times (last 10 s, and since measuring started).
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(p.missed ? kOrange : kInk));
                ImGui::TextUnformatted("Dropped frames (these 10 s, total)");
                char b[32];
                ImGui::SameLine(c1);
                snprintf(b, sizeof(b), "%u", p.missed);
                ImGui::TextUnformatted(b);
                ImGui::SameLine(c2);
                snprintf(b, sizeof(b), "%llu", (unsigned long long)p.missedTotal);
                ImGui::TextUnformatted(b);
                ImGui::SameLine(c3);
                snprintf(b, sizeof(b), "%u frames", p.dropFrames);
                ImGui::TextUnformatted(b);
                ImGui::PopStyleColor();
            }
            // Odd frames: can stutter without a missed refresh.
            static const char* const kOdd[4] = {"Display time handed in again", "Display time from another frame",
                                                "View drawn for another time", "Uneven hand-in"};
            for (int k = 0; k < 4; k++) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(p.oddWin[k] ? kOrange : kInk));
                ImGui::TextUnformatted(kOdd[k]);
                char b[32];
                ImGui::SameLine(c1);
                snprintf(b, sizeof(b), "%u", p.oddWin[k]);
                ImGui::TextUnformatted(b);
                ImGui::SameLine(c2);
                snprintf(b, sizeof(b), "%llu", (unsigned long long)p.oddTotal[k]);
                ImGui::TextUnformatted(b);
                ImGui::PopStyleColor();
            }
            ImGui::Dummy(ImVec2(0, S(4)));
            if (!p.haveDisplayTime)
                softText("The headset runtime can't share its display times, so the rows that end at display are unknown.");
            else
                softText("Dropped (median): the median of the last 100 frames just before a missed refresh. Release is when xrWaitFrame returns; display is when the headset runtime plans to show the frame. Frames per second comes from the time between releases. For dropped frames and the four counts below it, the first column is these 10 s and the second the total since measuring started. Those four can stutter without a missed refresh: the same display time handed in again, another frame's display time handed in, the view drawn for a different time than the frame is for, or frames handed in unevenly.");
        }
    }
    endCard(card);
    layerNotice(a);
}

// ------------------------------------------------------------------ push-to-talk
// Reads the layer's live controller events (ptt_shared.h). The block exists
// once DCS has run with push-to-talk on.
void pollPtt(App& a) {
    if (!a.ptt) {
        HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, pttSharedName());
        if (!m) return;
        a.ptt = (const PttShared*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(PttShared));
        CloseHandle(m);  // the view keeps the block alive
        if (!a.ptt) return;
    }
    const PttShared& s = *a.ptt;
    if (s.magic != kPttMagic) return;
    if (s.pid != a.pttPid) {  // DCS was restarted
        a.pttPid = s.pid;
        if (a.pttProc) CloseHandle(a.pttProc);
        a.pttProc = OpenProcess(SYNCHRONIZE, FALSE, s.pid);
        a.pttKeyFreed = false;
    }
    a.pttAlive = a.pttProc && WaitForSingleObject(a.pttProc, 0) == WAIT_TIMEOUT;
    // DCS crashed while talking: its layer can't release the key any more.
    if (a.pttProc && !a.pttAlive && s.keyDown && !a.pttKeyFreed) {
        a.pttKeyFreed = true;
        char key[sizeof(PttShared::key)];
        memcpy(key, (const void*)s.key, sizeof(key) - 1);
        key[sizeof(key) - 1] = 0;
        sendPttKey(pttKey(key), false);
    }
}

// A keyboard key or other choice, as a dropdown of `names`. Returns true when another was picked.
template <typename List>
bool keyPicker(const char* id, std::string& key, const List& names, ImVec2 at, float width, bool enabled) {
    bool changed = false;
    ImGui::SetCursorScreenPos(at);
    ImGui::SetNextItemWidth(width);
    ImGui::BeginDisabled(!enabled);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(6), S(6)));
    const float h = ImGui::GetFrameHeight();
    const bool open = ImGui::BeginCombo(id, key.c_str(), ImGuiComboFlags_NoArrowButton);
    if (!open) {  // a light chevron instead of the stock arrow
        const ImVec2 m(at.x + width - S(18), at.y + h * 0.5f);
        const ImVec2 v[3] = {ImVec2(m.x - S(4), m.y - S(2)), ImVec2(m.x, m.y + S(2)), ImVec2(m.x + S(4), m.y - S(2))};
        ImGui::GetWindowDrawList()->AddPolyline(v, 3, enabled ? kInkSoft : kGreyText, 0, S(1.6f));
    }
    if (open) {
        for (const auto& k : names) {
            const bool current = key == k.name;
            if (ImGui::Selectable(k.name, current) && !current) {
                key = k.name;
                changed = true;
            }
            if (current) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::PopStyleVar(2);
    ImGui::EndDisabled();
    return changed;
}

// What the controllers do, for debugging: the buttons held now, then the latest
// events. Hidden, to leave the page to its text; the log file has the events too.
constexpr bool kShowPttLog = false;
void pttLogBox(const Config& c, const PttShared* s, bool live, float width) {
    const float inner = width - 2 * padX();
    CardScope card = beginCard(width);
    const bool reading = live && GetTickCount64() - s->lastSyncMs < 1000;
    char held[sizeof(PttShared::held)] = "";
    if (reading) memcpy(held, (const void*)s->held, sizeof(held) - 1);
    ImGui::PushFont(g_bodyBold);
    ImGui::TextUnformatted("Controller buttons");
    ImGui::PopFont();
    ImGui::SameLine(0, S(16));
    const std::string now = !c.ptt                     ? "Switch on push-to-talk to see what you press."
                            : !live                    ? "Start DCS in VR to see what you press."
                            : !reading                 ? "DCS isn't reading your controllers right now."
                            : !s->controls             ? "No controllers found. Pick them up to wake them."
                            : held[0]                  ? std::string("Holding ") + held
                                                       : "Nothing held. Press a button to check that it arrives.";
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(held[0] ? kInk : kInkSoft));
    ImGui::TextUnformatted(now.c_str());
    ImGui::PopStyleColor();
    const uint32_t count = live ? s->eventCount : 0;
    const float rowH = ImGui::GetTextLineHeightWithSpacing();
    const uint32_t rows = 2;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    for (uint32_t i = 0; i < rows; i++) {
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(inner, rowH - ImGui::GetStyle().ItemSpacing.y));
        if (i >= count) continue;
        PttEvent e;
        memcpy(&e, (const void*)&s->ring[(count - 1 - i) % kPttEvents], sizeof(e));
        if (e.seq != count - i) continue;  // being overwritten; the next frame has it
        e.text[sizeof(e.text) - 1] = 0;
        char t[32];
        snprintf(t, sizeof(t), "%02d:%02d:%02d.%03d", e.hour, e.minute, e.second, e.ms);
        dl->AddText(p, kInkSoft, t);
        dl->AddText(ImVec2(p.x + S(112), p.y), e.isKey ? kOrange : kInk, e.text);
    }
    endCard(card);
}

void pagePtt(App& a, float width) {
    Config& c = a.cfg;
    float inner = width - 2 * padX();
    const bool layerOn = pageOn(a);
    const PttShared* s = a.ptt && a.ptt->magic == kPttMagic ? a.ptt : nullptr;
    const bool live = c.ptt && s && a.pttAlive && s->enabled;

    CardScope card = beginCard(width);
    ImGui::PushFont(g_title);
    ImGui::TextUnformatted("Push-to-talk for SRS");
    ImGui::PopFont();
    softText("SRS (SimpleRadio Standalone) is a free voice chat app for talking to other players, used on many DCS servers "
             "such as Project Overlord. It lets you bind a keyboard key or HOTAS button that you press to talk over the "
             "radio, hence push-to-talk.");
    softText("But SRS can't bind VR controller buttons. It does include a setting called \"Allow INCOCKPIT DCS Controlled "
             "PTT\", but many DCS modules do not support it. This is where BitXR comes in.");
    softText("To use it, bind \"COMM Push to talk (VOIP)\" in DCS to any VR controller button or combo, in each aircraft you "
             "fly. BitXR will listen to it and convert it to the keyboard key you set below. In SRS, set \"Push To Talk - "
             "PTT\" to that same key and you are good to go. Note that BitXR picks up the button whether or not your hand "
             "grips the stick or throttle in the VR cockpit.");
    divider(inner);
    if (switchRow("##ptt", "Use push-to-talk with VR controllers",
                  "Turn this on if you use SRS and fly with VR controllers. You may also need to enable it for your "
                  "aircraft below.", c.ptt, inner, layerOn)) {
        c.ptt = !c.ptt;
        writeIni(a);
    }
    divider(inner);
    {
        // The aircraft flown now and its binding, with a switch remembered for each aircraft.
        char aircraft[sizeof(PttShared::aircraft)] = "", profile[sizeof(PttShared::profile)] = "",
             binding[sizeof(PttShared::binding)] = "";
        uint32_t state = DcsBinding::kNoAircraft;
        for (int tries = 0; live && tries < 100; tries++) {  // the layer writes them rarely, and in microseconds
            const uint32_t seq = s->bindingSeq;
            MemoryBarrier();
            memcpy(aircraft, (const void*)s->aircraft, sizeof(aircraft) - 1);
            memcpy(profile, (const void*)s->profile, sizeof(profile) - 1);
            memcpy(binding, (const void*)s->binding, sizeof(binding) - 1);
            state = s->bindingState;
            MemoryBarrier();
            if (!(seq & 1) && seq == s->bindingSeq) break;
        }
        const bool flying = state != DcsBinding::kNoAircraft;
        auto entry = c.pttAircraft.find(profile);
        const bool onHere = flying && entry != c.pttAircraft.end() && entry->second;
        const bool bound = state == DcsBinding::kBound;
        const std::string title = std::string("Active aircraft: ") + (flying ? aircraft : "none");
        const std::string what =
            !flying ? std::string(c.ptt ? "Come" : "Turn on push-to-talk above, then come") +
                          " back here once you're in the cockpit of an aircraft to enable PTT for it. BitXR PTT is on "
                          "by default for the Spitfire, FW 190 A-8 and FW 190 D-9."
            : bound ? std::string("Your talk button: ") + binding
                      : "\"COMM Push to talk (VOIP)\" isn't bound to a VR controller in this aircraft.";
        const char* hint = !bound   ? "Bind it in DCS and it will show up here."
                           : onHere ? "Turn this off if \"Allow INCOCKPIT DCS Controlled PTT\" in SRS works for this aircraft."
                                    : "Turn this on if \"Allow INCOCKPIT DCS Controlled PTT\" in SRS does not work for this aircraft.";
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner - S(52) - S(24));
        ImGui::PushFont(g_bodyBold);
        ImGui::TextUnformatted(title.c_str());
        ImGui::PopFont();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(!flying           ? kInkSoft
                                                                             : !bound && onHere ? kOrange
                                                                                                : kInk));
        ImGui::TextUnformatted(what.c_str());
        ImGui::PopStyleColor();
        if (flying) softText(hint);
        ImGui::PopTextWrapPos();
        const ImVec2 after = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos(ImVec2(p.x + inner - S(52), p.y + S(2)));
        if (toggle("##pttaircraft", onHere, layerOn && flying)) {
            c.pttAircraft[profile] = !onHere;
            writeIni(a);
        }
        ImGui::SetCursorScreenPos(after);
        ImGui::Dummy(ImVec2(0, 0));
    }
    divider(inner);
    {
        // The key, with a badge that lights up while it is held down.
        const bool pressed = live && s->keyDown;
        const char *on = "PRESSED", *off = "RELEASED";
        const float bw = std::max(badgeWidth(on), badgeWidth(off)), kw = S(140), gap = S(12);
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner - bw - kw - gap - S(24));
        ImGui::PushFont(g_bodyBold);
        ImGui::TextUnformatted("Designated keyboard key");
        ImGui::PopFont();
        softText("Set \"Push To Talk - PTT\" in SRS to the same key. Choose one you don't use in DCS.");
        ImGui::PopTextWrapPos();
        ImVec2 after = ImGui::GetCursorScreenPos();
        const float kh = ImGui::GetFrameHeight();
        ImGui::PushFont(g_small);
        const float bh = ImGui::GetFontSize() + S(12);
        ImGui::PopFont();
        badge(ImVec2(p.x + inner - kw - gap - bw, p.y + S(4) + (kh - bh) * 0.5f), pressed ? on : off,
              pressed ? kPeach : kGrey, pressed ? rgb(255, 255, 255) : kGreyText, bw);
        if (keyPicker("##pttkey", c.pttKey, kPttKeys, ImVec2(p.x + inner - kw, p.y + S(4)), kw, layerOn)) {
            writeIni(a);
        }
        ImGui::SetCursorScreenPos(ImVec2(after.x, std::max(after.y, p.y + S(4) + kh)));
        ImGui::Dummy(ImVec2(0, 0));
    }
    endCard(card);
    if (kShowPttLog) pttLogBox(c, s, live, width);
    layerNotice(a);
}

// ------------------------------------------------------------------ frame
// ------------------------------------------------------------------ keyboard
void pageKeys(App& a, float width) {
    Config& c = a.cfg;
    CardScope card = beginCard(width);
    const float inner = width - 2 * padX();
    const bool layerOn = pageOn(a);
    ImGui::PushFont(g_title);
    ImGui::TextUnformatted("Keyboard");
    ImGui::PopFont();
    softText("Switch BitXR features on and off in flight. No keys are set until you choose them here. Choose combinations "
             "that DCS doesn't use, because DCS sees the keys too: Ctrl with F10, F11 or F12, for example, are views in DCS.");
    divider(inner);
    ImGui::Dummy(ImVec2(0, S(4)));
    const char* names[kKeysInApp] = {"Disable SSAO", "Foveate SSAO", "Foveate geometry", "Pacing", "Overlay", "Eye tracking"};
    const float kw = S(130), bx = S(84);
    bool changed = false;
    std::string note;
    for (int i = 0; i < kKeysInApp; i++) {
        Hotkey& k = c.hotkeys[i];
        ImGui::PushID(i);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = ImGui::GetFrameHeight();
        ImGui::AlignTextToFramePadding();
        ImGui::PushFont(g_bodyBold);
        ImGui::TextUnformatted(names[i]);
        ImGui::PopFont();
        const float x = p.x + inner - kw - S(16) - 3 * bx;
        ImGui::BeginDisabled(!layerOn);
        struct {
            const char* label;
            bool* on;
        } mods[] = {{"Ctrl", &k.ctrl}, {"Alt", &k.alt}, {"Shift", &k.shift}};
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(3), S(3)));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(4));
        ImGui::PushStyleColor(ImGuiCol_CheckMark, ImGui::ColorConvertU32ToFloat4(kPine));
        for (int m = 0; m < 3; m++) {
            ImGui::SetCursorScreenPos(ImVec2(x + m * bx, p.y + (h - ImGui::GetFrameHeight()) * 0.5f));
            changed |= ImGui::Checkbox(mods[m].label, mods[m].on);
        }
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
        ImGui::EndDisabled();
        std::string key = kHotkeyNames[k.key].name;
        if (keyPicker("##key", key, kHotkeyNames, ImVec2(p.x + inner - kw, p.y), kw, layerOn)) {
            for (int n = 0; n < (int)std::size(kHotkeyNames); n++)
                if (key == kHotkeyNames[n].name) k.key = n;
            changed = true;
        }
        ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h + S(6)));
        ImGui::Dummy(ImVec2(0, 0));
        ImGui::PopID();
        if (k.shiftedNumpad() && note.empty())
            note = toString(k) + " won't work: Windows turns Shift with a numpad digit into another key.";
        for (int j = 0; j < i && k.bound(); j++)
            if (c.hotkeys[j] == k) note = std::string(names[j]) + " and " + names[i] + " both use " + toString(k) + ".";
    }
    if (!note.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kOrange));
        ImGui::TextWrapped("%s", note.c_str());
        ImGui::PopStyleColor();
    }
    if (changed) writeIni(a);  // ticks without a key stay on the page, and count once one is chosen
    endCard(card);
    layerNotice(a);
}

// ---------------------------------------------------------------- thumbstick
// [tilt]: a controller's tilt goes to DCS as its thumbstick (../tilt.h).
void pageThumb(App& a, float width) {
    Config& c = a.cfg;
    CardScope card = beginCard(width);
    const float inner = width - 2 * padX();
    const bool layerOn = pageOn(a), inGame = !a.playing.empty();
    // Tighter than the other pages: it has to fit the window without a scroll bar.
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, S(4)));
    ImGui::PushFont(g_title);
    ImGui::TextUnformatted("Thumbstick");
    ImGui::PopFont();
    softText("Physical rudder pedals are the best way to control an aircraft rudder. In their absence, BitXR lets you use "
             "a VR controller instead: rotate your wrist, and the rudder follows. This gives you much better precision and "
             "control than the controller's small thumbstick. If you prefer the thumbstick, BitXR can also steady an old "
             "one that stutters.");
    softText("In the DCS controls, assign the rudder to \"Left: Joystick X\" or \"Right: Joystick X\". Tilting also works "
             "well for moving a cursor on a cockpit display: use Joystick X and Y. Tilting may take a bit of time to "
             "master, so give it some practice, and soon you'll fly with a precision the thumbstick can't give you.");
    divider(inner);
    // Read again once a second: the VR setup may just have found the controllers.
    static tilt::Found found;
    static double readAt = -10;
    if (now() - readAt > 1) readAt = now(), found = tilt::readFound();
    {
        const bool setup = vrsetup::running(vrsetup::Mode::kTilt);
        const char* label = setup ? "Close VR setup" : "Set up in VR";
        const std::string st = vrsetup::status();
        std::string note = "Start here. Adjust the tilt range, dampening and dead zones.";
        if (inGame && !setup) note = "Close " + a.playing + " to open the setup.";
        else if (setup && st == "The setup is showing in the headset.")
            note = "Tilt each controller to try it, and press Done when it feels right.";
        else if (!vrsetup::running(vrsetup::Mode::kView) && !st.empty() && st != "Closed." && st != "Done.") note = st;
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::BeginGroup();
        ImGui::PushFont(g_bodyBold);
        ImGui::TextUnformatted("Headset setup");
        ImGui::PopFont();
        ImGui::PushTextWrapPos(p.x + inner - buttonWidth(label) - S(24) - ImGui::GetWindowPos().x);
        softText(note.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
        const ImVec2 end = ImGui::GetCursorScreenPos();
        if (button("tiltsetup", label, ImVec2(p.x + inner - buttonWidth(label), p.y + S(2)),
                   layerOn && (setup || (!inGame && !vrsetup::running())), !setup)) {
            if (setup) vrsetup::stop();
            else vrsetup::start(vrsetup::Mode::kTilt);
        }
        ImGui::SetCursorScreenPos(ImVec2(end.x, std::max(end.y, p.y + S(44))));
        ImGui::Dummy(ImVec2(0, S(4)));
    }
    const bool usable = layerOn && found.seen;
    leadText(inner, "Switch button:", "In DCS, every flight starts on the thumbstick, so the plane doesn't move before your "
                                      "hands are in place. Tap the switch button to fly by tilt, and tap again whenever you need "
                                      "the thumbstick in the cockpit. However you hold the controller when you tap for tilt is "
                                      "the new centre.");
    softText("Only a quick tap counts, so you can rest a finger on the button. DCS sees it too, so pick one you don't use "
             "there. The thumb rest, the flat spot beside the thumbstick, is ideal. Close DCS to change it.");
    for (int h = 0; h < 2; h++) {
        ImGui::PushID(h);
        divider(inner);
        const ImVec2 top = ImGui::GetCursorScreenPos();
        ImGui::PushFont(usable ? g_bodyBold : g_body);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(usable ? kInk : kInkSoft));
        ImGui::TextUnformatted(h ? "Right controller" : "Left controller");
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::PushTextWrapPos(top.x + inner - S(230 + 24) - ImGui::GetWindowPos().x);
        softText("Steady its thumbstick, and fly by tilt when you need it.");
        ImGui::PopTextWrapPos();
        const ImVec2 below = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos(ImVec2(top.x + inner - S(56), top.y + S(6)));
        if (toggle("##on", c.tilt.on[h], usable)) {
            c.tilt.on[h] = !c.tilt.on[h];
            writeIni(a);
        }
        ImGui::SetCursorScreenPos(ImVec2(below.x, std::max(below.y, top.y + S(42)) + S(4)));
        const bool switches = usable && c.tilt.on[h];
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::PushFont(usable ? g_bodyBold : g_body);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(usable ? kInk : kInkSoft));
        ImGui::TextUnformatted("Switch button");
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::PushTextWrapPos(p.x + inner - S(230 + 24) - ImGui::GetWindowPos().x);
        softText("Tap it to go from thumbstick to tilt and back.");
        ImGui::PopTextWrapPos();
        const ImVec2 after = ImGui::GetCursorScreenPos();
        const tilt::Button& chosen = tilt::buttonOf(h, c.tilt.switchButton[h]);
        std::vector<tilt::Button> list;
        for (int i = 0; i < tilt::kButtonCount; i++)
            if (&tilt::kButtons[i] == &chosen || found.buttons[h] >> i & 1) list.push_back(tilt::kButtons[i]);
        const float kw = S(230);
        std::string name = chosen.name;
        if (keyPicker("##button", name, list, ImVec2(p.x + inner - kw, p.y), kw, switches && !inGame)) {  // a game has asked for it as it started
            for (const tilt::Button& b : list)
                if (name == b.name) c.tilt.switchButton[h] = b.id;
            writeIni(a);
        }
        ImGui::SetCursorScreenPos(ImVec2(after.x, std::max(after.y, p.y + S(42))));
        ImGui::Dummy(ImVec2(0, 0));
        if (h) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(usable ? kInk : kInkSoft));
            if (switchRow("##fires", "Fire with the trigger",
                          "Shoot without holding the cockpit stick while tilt is on. Needs a keyboard key on your guns in "
                          "DCS, which BitXR presses for you.",
                          c.tilt.triggerFires, switches, inner)) {
                c.tilt.triggerFires = !c.tilt.triggerFires;
                writeIni(a);
            }
            ImGui::PopStyleColor();
        }
        ImGui::PopID();
    }
    ImGui::PopStyleVar();
    endCard(card);
    layerNotice(a);
}

#include "eye_page.inl"

void navItem(App& a, const char* label, Page page, float width, float h) {
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushID(label);
    bool clicked = ImGui::InvisibleButton("nav", ImVec2(width, h));
    bool hover = ImGui::IsItemHovered();
    ImGui::PopID();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    bool cur = a.page == page;
    if (cur)
        dl->AddRectFilled(p, ImVec2(p.x + width, p.y + h), kPine, S(kCtrlR));
    else if (hover)
        dl->AddRectFilled(p, ImVec2(p.x + width, p.y + h), mix(kNavBg, kInkSoft, 0.1f), S(kCtrlR));
    ImGui::PushFont(g_bodyBold);
    dl->AddText(ImVec2(p.x + S(16), p.y + (h - ImGui::GetFontSize()) * 0.5f), cur ? kPineText : inThisGame(a, page) ? kInk : kGreyText, label);
    ImGui::PopFont();
    if (clicked) a.page = page;
}

// [fov]: the view DCS draws, four edges per eye, set in the headset with DCS closed.
void pageView(App& a, float width) {
    Config& c = a.cfg;
    CardScope card = beginCard(width);
    float inner = width - 2 * padX();
    ImVec2 t0 = ImGui::GetCursorScreenPos();
    ImGui::PushFont(g_title);
    ImGui::TextUnformatted("Field of view");
    float titleH = ImGui::GetItemRectSize().y;
    ImGui::PopFont();
    const bool layerOn = pageOn(a), inGame = !a.playing.empty();
    if (labelledSwitch("##fov", "Turn on", c.fovOn, t0.x + inner, t0.y + (titleH - S(28)) * 0.5f, nullptr, layerOn && !inGame)) {
        c.fovOn = !c.fovOn;
        writeIni(a);
    }
    const bool setup = vrsetup::running(vrsetup::Mode::kView);
    softText("Cut the view down to what you can see through your lenses. DCS then draws less, for more fps and less "
             "GPU load. It's an alternative to FOV tangents in Virtual Desktop and similar tools, so leave those at 100% "
             "if you want to set the FOV here.");
    ImGui::Dummy(ImVec2(0, S(6)));
    float headset[2][4];
    const bool known = fov::readHeadsetView(headset);
    {
        // The headset setup: laid out like a switch row, with its button where the switch would be.
        const char* label = setup ? "Click to close VR setup" : "Click to set up in VR";
        const std::string st = vrsetup::status();
        std::string note = "Adjust the field of view while looking through your lenses.";
        if (inGame && !setup && c.fovOn) note = "While " + a.playing + " is running, you can change the offsets, soft edges and the nose-edge fix. Close " + a.playing + " to change the rest.";
        else if (setup && st == "The setup is showing in the headset.") note = "Use the panel floating in front of you, then press Done.";
        else if (!st.empty() && st != "Closed." && st != "Done.") note = st;
        else if (!known) note = "Open this once to unlock the sliders.";
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::BeginGroup();
        ImGui::PushFont(g_bodyBold);
        ImGui::TextUnformatted("Headset setup");
        ImGui::PopFont();
        ImGui::PushTextWrapPos(p.x + inner - buttonWidth(label) - S(24) - ImGui::GetWindowPos().x);
        softText(note.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
        const ImVec2 end = ImGui::GetCursorScreenPos();
        if (button("vrsetup", label, ImVec2(p.x + inner - buttonWidth(label), p.y + S(2)),
                   layerOn && (setup || (!inGame && !vrsetup::running())), !setup)) {
            if (setup) vrsetup::stop();
            else vrsetup::start(vrsetup::Mode::kView);
        }
        ImGui::SetCursorScreenPos(ImVec2(end.x, std::max(end.y, p.y + S(44))));
        ImGui::Dummy(ImVec2(0, 0));
    }
    const bool active = layerOn && known && (c.fovOn || setup);
    bool ch = false;
    ImGui::Dummy(ImVec2(0, S(4)));
    {
        // Five sliders for both eyes; the app writes the edges they give (fov.h).
        const fov::Shape m = known ? fov::full(headset) : fov::Shape{108, 80, 99, 0, 0};
        fov::Shape s = known ? fov::shape(c, headset) : m;
        struct Row {
            const char *name, *help;
        };
        const Row rows[5] = {
            {"Horizontal field of view", "Horizontal field of view: how wide you see, from far left to far right. This is the number headsets advertise."},
            {"Binocular overlap", "Binocular overlap: the middle part both eyes see. Less overlap means less depth towards the sides."},
            {"Vertical field of view", "Vertical field of view: how far you see from top to bottom."},
            {"Vertical offset", "Vertical offset: moves the view up or down, also while flying. 0 is your headset's own centre."},
            {"Horizontal offset", "Horizontal offset: moves the view left or right, also while flying, if your headset sits unevenly."}};
        for (int k = 0; k < 5; k++) {
            float lo, hi, step;
            fov::range(k, s, m, lo, hi, step);
            float v = std::clamp(fov::field(s, k), lo, hi);
            char id[16];
            snprintf(id, sizeof(id), "##fov%d", k);
            if (sliderRow(a, rows[k].name, rows[k].help, id, &v, lo, hi, step < 0.5f ? "%.2f\xC2\xB0" : "%.1f\xC2\xB0", inner,
                          active && (!inGame || k >= 3))) {  // the offsets stay live in flight
                fov::field(s, k) = v >= hi - 0.25f && k < 3 ? hi : std::round(v / step) * step;
                fov::store(c, s, headset);
                ch = true;
            }
        }
        float fade = c.fovSmear;
        if (sliderRow(a, "Soft edges", "Fades the picture to black over this many degrees inside its edges. 0 is off. Can be changed while flying.",
                      "##fovsoft", &fade, 0.0f, 5.0f, "%.1f\xC2\xB0", inner, active)) {
            c.fovSmear = std::round(fade * 2) / 2;
            ch = true;
        }
    }
    {
        // An experiment: in the headset setup and in DCS.
        ImGui::Dummy(ImVec2(0, S(4)));
        if (switchRow("##fovnose", "Fix Virtual Desktop's nose-edge distortion",
                      "Virtual Desktop's FOV tangents can smear the picture's edge next to your nose. Turn this on to fix that when setting the field of view here.",
                      c.fovNoseFix, inner, active)) {
            c.fovNoseFix = !c.fovNoseFix;
            ch = true;
        }
#if 0  // The settings the soft edges were tuned with. Config reads fixed values in their place.
        float v = c.fovSmear;
        if (sliderRow(a, "Edge smear", "Edge smear: past each edge, the picture is mirrored, blurred, and fades to black over this many degrees. At 0, a yellow line marks the edge and beyond it is black. It also shows in DCS while Field of view is on, and its settings take effect while flying.",
                      "##fovsmear", &v, 0.0f, 15.0f, "%.1f\xC2\xB0", inner, active)) {
            c.fovSmear = std::round(v * 2) / 2;
            ch = true;
        }
        const bool on = active && c.fovSmear > 0;
        ImGui::Dummy(ImVec2(0, S(4)));
        if (switchRow("##fovsmearcolour", "Colour only",
                      "Past the edge, only the colour at the edge is stretched outwards, heavily blurred, instead of a mirror of the picture. No shapes, so nothing moves the wrong way when you turn your head.",
                      c.fovSmearColour, inner, on)) {
            c.fovSmearColour = !c.fovSmearColour;
            ch = true;
        }
        float in = c.fovSmearInside;
        if (sliderRow(a, "Blur starts inside", "Blur starts inside: how many pixels inside the edge the picture starts to blur, so it runs into the mirror past the edge.",
                      "##fovsmearinside", &in, 0.0f, 32.0f, "%.0f px", inner, on)) {
            c.fovSmearInside = std::round(in);
            ch = true;
        }
        float b = c.fovSmearBlur;
        if (sliderRow(a, "Blur at the start", "Blur at the start: how blurred the picture is where the blur starts. At 0 it is sharp there.",
                      "##fovsmearblur", &b, 0.0f, 100.0f, "%.0f%%", inner, on)) {
            c.fovSmearBlur = std::round(b);
            ch = true;
        }
        float be = c.fovSmearBlurEnd;
        if (sliderRow(a, "Blur at the end", "Blur at the end: how blurred the mirror is at the outer end of the smear. The blur grows evenly from the start to here.",
                      "##fovsmearblurend", &be, 0.0f, 100.0f, "%.0f%%", inner, on)) {
            c.fovSmearBlurEnd = std::round(be);
            ch = true;
        }
        ImGui::Dummy(ImVec2(0, S(4)));
        if (switchRow("##fovsmearnarrow", "Narrow blur strips",
                      "In DCS, the blur reads only a narrow strip along each edge, just what the smear mirrors, so it costs less. The blur then averages only that strip. Not shown in the headset setup.",
                      c.fovSmearNarrow, inner, on)) {
            c.fovSmearNarrow = !c.fovSmearNarrow;
            ch = true;
        }
#endif
    }
    if (ch) a.pending = true;
    endCard(card);
    layerNotice(a);
    if (layerOn && !c.fovOn && !setup)
        noticeBox("Field of view is off", inGame ? ("Close " + a.playing + " to turn it on.").c_str() : "Turn it on at the top of this page to use these settings.");
    else if (layerOn && c.fovOn && inGame && a.log.fresh && a.log.attached && !a.log.fovTaken)
        noticeBox(("The new field of view starts the next time " + a.playing + " starts").c_str(), (a.playing + " takes its view only when it starts.").c_str());
}

void drawFrame(App& a) {
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("root", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus |
                     ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    bg->AddRectFilledMultiColor(ImVec2(0, 0), io.DisplaySize, kSageTop, kSageTop, kSageBottom, kSageBottom);

    // Left navigation.
    float navW = S(220);
    bg->AddRectFilled(ImVec2(0, 0), ImVec2(navW, io.DisplaySize.y), kNavBg);
    ImGui::SetCursorPos(ImVec2(S(18), S(22)));
    ImGui::BeginGroup();
    sectionLabel("BITXR");
    ImGui::Dummy(ImVec2(0, S(6)));
    constexpr struct {
        const char* label;
        Page page;
    } kMenu[] = {{"Home", Page::kHome},
                 {"Field of view", Page::kView},
                 {"Geometry", Page::kFoveation},
                 {"Eye tracking", Page::kEye},
                 {"Effects", Page::kEffects},
                 {"Pacing", Page::kPacing},
                 {"Push-to-talk", Page::kPtt},
                 {"Overlay", Page::kOverlay},
                 {"Keyboard", Page::kKeys},
                 {"Thumbstick", Page::kThumb},
                 {"Tips", Page::kTips},
                 {"About", Page::kAbout}};
    // Closer together when the window is short, so the menu ends above the version.
    const ImVec2 menu = ImGui::GetCursorPos();
    const float pitch = std::clamp((io.DisplaySize.y - S(52) - menu.y) / (float)std::size(kMenu), S(24), S(44));
    for (int i = 0; i < (int)std::size(kMenu); i++) {
        ImGui::SetCursorPos(ImVec2(menu.x, menu.y + pitch * i));
        navItem(a, kMenu[i].label, kMenu[i].page, navW - S(36), pitch - S(4));
    }
    ImGui::EndGroup();
    {
        ImGui::SetCursorPos(ImVec2(S(18), io.DisplaySize.y - S(40)));
        ImGui::PushFont(g_bodyBold);
        ImGui::TextUnformatted("BitXR");
        ImGui::PopFont();
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kInkSoft));
        ImGui::TextUnformatted("v" BITXR_VERSION);
        ImGui::PopStyleColor();
    }

    // The page (scrolls if the window is too small).
    float contentX = navW + S(18), contentW = io.DisplaySize.x - contentX - S(18);
    float w = contentW - S(4);
    a.help = a.helpNext;
    a.helpNext = nullptr;
    float top = S(16);
    ImGui::SetCursorPos(ImVec2(contentX, top));
    ImGui::BeginChild("content", ImVec2(contentW + S(12), std::max(S(60), io.DisplaySize.y - top)),
                      ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    if (a.page == Page::kHome)
        pageHome(a, w);
    else if (a.page == Page::kView)
        pageView(a, w);
    else if (a.page == Page::kFoveation)
        pageFoveation(a, w);
    else if (a.page == Page::kEffects)
        pageEffects(a, w);
    else if (a.page == Page::kOverlay)
        pageOverlay(a, w);
    else if (a.page == Page::kKeys)
        pageKeys(a, w);
    else if (a.page == Page::kThumb)
        pageThumb(a, w);
    else if (a.page == Page::kPtt)
        pagePtt(a, w);
    else if (a.page == Page::kPacing)
        a.cfg.pacingDebug ? pagePacingDebug(a, w) : pagePacing(a, w);
    else if (a.page == Page::kTips)
        pageTips(a, w);
    else if (a.page == Page::kEye)
        pageEye(a, w);
    else
        pageAbout(a, w);
    ImGui::EndChild();
    ImGui::End();
}

// ------------------------------------------------------------------ style
void applyStyle() {
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 0;
    st.FrameRounding = kCtrlR;
    st.GrabRounding = kCtrlR - 1;
    st.PopupRounding = kCtrlR;
    st.ChildRounding = 0;
    st.FramePadding = ImVec2(14, 9);
    st.ItemSpacing = ImVec2(10, 8);
    st.GrabMinSize = 22;
    st.ScrollbarSize = 10;
    st.ScrollbarRounding = 3;
    st.PopupBorderSize = 1;
    st.WindowPadding = ImVec2(0, 0);
    ImVec4* c = st.Colors;
    c[ImGuiCol_Text] = ImGui::ColorConvertU32ToFloat4(kInk);
    c[ImGuiCol_TextDisabled] = ImGui::ColorConvertU32ToFloat4(kGreyText);
    c[ImGuiCol_FrameBg] = rgbv(255, 255, 252);
    c[ImGuiCol_FrameBgHovered] = rgbv(244, 246, 238);
    c[ImGuiCol_FrameBgActive] = rgbv(236, 240, 230);
    c[ImGuiCol_SliderGrab] = ImGui::ColorConvertU32ToFloat4(kPine);
    c[ImGuiCol_SliderGrabActive] = ImGui::ColorConvertU32ToFloat4(kOrange);
    c[ImGuiCol_PopupBg] = rgbv(252, 250, 244);
    c[ImGuiCol_Border] = ImGui::ColorConvertU32ToFloat4(kCardEdge);
    c[ImGuiCol_Header] = rgbv(218, 238, 226);
    c[ImGuiCol_HeaderHovered] = rgbv(226, 240, 230);
    c[ImGuiCol_HeaderActive] = rgbv(206, 230, 216);
    c[ImGuiCol_Button] = rgbv(255, 255, 252);
    c[ImGuiCol_ButtonHovered] = rgbv(244, 246, 238);
    c[ImGuiCol_ButtonActive] = rgbv(236, 240, 230);
    c[ImGuiCol_ScrollbarBg] = rgbv(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = rgbv(120, 140, 128, 140);
    c[ImGuiCol_ScrollbarGrabHovered] = rgbv(100, 120, 108, 180);
    c[ImGuiCol_ScrollbarGrabActive] = rgbv(80, 100, 88, 200);
    st.FrameBorderSize = 1;
}

void loadFonts(float scale) {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    const char* regular = "C:\\Windows\\Fonts\\segoeui.ttf";
    const char* semibold = "C:\\Windows\\Fonts\\seguisb.ttf";
    g_body = io.Fonts->AddFontFromFileTTF(regular, 17.0f * scale);
    if (!g_body) g_body = io.Fonts->AddFontDefault();
    g_bodyBold = io.Fonts->AddFontFromFileTTF(semibold, 17.0f * scale);
    if (!g_bodyBold) g_bodyBold = g_body;
    g_title = io.Fonts->AddFontFromFileTTF(semibold, 30.0f * scale);
    if (!g_title) g_title = g_body;
    g_small = io.Fonts->AddFontFromFileTTF(semibold, 13.0f * scale);
    if (!g_small) g_small = g_body;
    io.FontDefault = g_body;
}

// ------------------------------------------------------------------ D3D
ComPtr<ID3D11Device> g_device;
ComPtr<ID3D11DeviceContext> g_ctx;
ComPtr<IDXGISwapChain> g_swap;
ComPtr<ID3D11RenderTargetView> g_rtv;
UINT g_resizeW = 0, g_resizeH = 0;

void createRtv() {
    ComPtr<ID3D11Texture2D> back;
    g_swap->GetBuffer(0, IID_PPV_ARGS(&back));
    g_device->CreateRenderTargetView(back.Get(), nullptr, &g_rtv);
}

LRESULT WINAPI wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return true;
    switch (msg) {
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                g_resizeW = LOWORD(lp);
                g_resizeH = HIWORD(lp);
            }
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
            mm->ptMinTrackSize.x = (LONG)S(860);
            mm->ptMinTrackSize.y = (LONG)S(600);
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool savePng(ID3D11Texture2D* tex, const std::wstring& path) {
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> st;
    if (FAILED(g_device->CreateTexture2D(&d, nullptr, &st))) return false;
    g_ctx->CopyResource(st.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    std::vector<uint8_t> bgra((size_t)d.Width * d.Height * 4);
    for (UINT y = 0; y < d.Height; y++) {
        const uint8_t* s = (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
        uint8_t* o = &bgra[(size_t)y * d.Width * 4];
        for (UINT x = 0; x < d.Width; x++) {  // RGBA -> BGRA
            o[4 * x] = s[4 * x + 2];
            o[4 * x + 1] = s[4 * x + 1];
            o[4 * x + 2] = s[4 * x];
            o[4 * x + 3] = 255;
        }
    }
    g_ctx->Unmap(st.Get(), 0);
    ComPtr<IWICImagingFactory> f;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    if (SUCCEEDED(hr)) hr = f->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
    if (SUCCEEDED(hr)) hr = enc->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize(d.Width, d.Height);
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&pf);
    if (SUCCEEDED(hr)) hr = frame->WritePixels(d.Height, d.Width * 4, (UINT)bgra.size(), bgra.data());
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();
    return SUCCEEDED(hr);
}

// Closes the windows of other copies of the app (another version, or the same
// app at another path), so only the one just started stays open and nothing
// holds the installed exe while it updates it. Waits up to 3 s for each to exit.
void closeOtherCopies(const wchar_t* ownClass) {
    struct Ctx {
        const wchar_t* own;
        std::vector<HWND> found;
    } ctx{ownClass, {}};
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            auto* c = (Ctx*)lp;
            wchar_t cls[64];
            if (GetClassNameW(h, cls, 64) && (!wcsncmp(cls, L"bitxr_ui", 8) || !wcsncmp(cls, L"oxring_ui", 9)) &&
                wcscmp(cls, c->own) != 0)  // oxring_ui: the app before it was BitXR
                c->found.push_back(h);
            return TRUE;
        },
        (LPARAM)&ctx);
    for (HWND h : ctx.found) {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, pid);
        PostMessageW(h, WM_CLOSE, 0, 0);
        if (proc) {
            WaitForSingleObject(proc, 3000);
            CloseHandle(proc);
        }
    }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    applyTheme(L"rosepine");
    std::wstring screenshot;
    Page startPage = Page::kHome;
    float scroll = 0;            // --scroll n: mouse-wheel notches down, before the clicks
    std::vector<ImVec2> clicks;  // --click x,y (client pixels), replayed before a --screenshot; for tests
    for (int i = 1; i < argc; i++) {
        float cx, cy;
        if (!wcscmp(argv[i], L"--scroll") && i + 1 < argc) scroll = (float)_wtof(argv[++i]);
        if (!wcscmp(argv[i], L"--theme") && i + 1 < argc) applyTheme(argv[++i]);
        if (!wcscmp(argv[i], L"--click") && i + 1 < argc && swscanf_s(argv[++i], L"%f,%f", &cx, &cy) == 2)
            clicks.push_back(ImVec2(cx, cy));
        if (!wcscmp(argv[i], L"--screenshot") && i + 1 < argc) screenshot = argv[++i];
        if (!wcscmp(argv[i], L"--page") && i + 1 < argc) {
            i++;
            if (!wcscmp(argv[i], L"geometry") || !wcscmp(argv[i], L"foveation")) startPage = Page::kFoveation;
            if (!wcscmp(argv[i], L"view")) startPage = Page::kView;
            if (!wcscmp(argv[i], L"ssao") || !wcscmp(argv[i], L"effects")) startPage = Page::kEffects;
            if (!wcscmp(argv[i], L"overlay")) startPage = Page::kOverlay;
            if (!wcscmp(argv[i], L"keyboard")) startPage = Page::kKeys;
            if (!wcscmp(argv[i], L"thumbstick")) startPage = Page::kThumb;
            if (!wcscmp(argv[i], L"ptt")) startPage = Page::kPtt;
            if (!wcscmp(argv[i], L"pacing")) startPage = Page::kPacing;
            if (!wcscmp(argv[i], L"tips")) startPage = Page::kTips;
            if (!wcscmp(argv[i], L"about")) startPage = Page::kAbout;
            if (!wcscmp(argv[i], L"eye")) startPage = Page::kEye;
        }
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // The layer's switch in HKLM, started as administrator by the app itself (setLayerEnabled).
    for (int i = 1; i + 1 < argc; i++)
        if (!wcscmp(argv[i], L"--set-layer")) return setPcLayer(!wcscmp(argv[i + 1], L"1"));
#ifndef BITXR_MSI
    // From Apps & features: --uninstall, with a confirmation, and no window.
    // (The MSI variant is uninstalled by Windows Installer instead.)
    for (int i = 1; i < argc; i++)
        if (!wcscmp(argv[i], L"--uninstall")) {
            if (!confirmUninstall(nullptr)) return 0;
            bool selfDelete = false;
            std::string err = uninstallLayer(&selfDelete);
            std::wstring msg = err.empty() ? L"BitXR was uninstalled." : std::wstring(err.begin(), err.end());
            MessageBoxW(nullptr, msg.c_str(), L"BitXR", err.empty() ? MB_ICONINFORMATION : MB_ICONERROR);
            if (selfDelete) removeSelf();
            return err.empty() ? 0 : 1;
        }
#endif

    // One window per copy of the app: starting it again brings the open window
    // to the front. Keyed by the exe's path ...
    wchar_t self[MAX_PATH];
    DWORD selfLen = GetModuleFileNameW(nullptr, self, MAX_PATH);
    uint32_t pathHash = 2166136261u;  // FNV-1a of the lower-case path
    for (DWORD i = 0; i < selfLen; i++) pathHash = (pathHash ^ (uint32_t)towlower(self[i])) * 16777619u;
    // ... and its write time, so a replaced exe counts as another copy. Any other
    // copy (an older version, a new download) is closed: the last one started wins.
    WIN32_FILE_ATTRIBUTE_DATA selfInfo;
    if (GetFileAttributesExW(self, GetFileExInfoStandard, &selfInfo)) {
        const uint8_t* t = (const uint8_t*)&selfInfo.ftLastWriteTime;
        for (size_t i = 0; i < sizeof(FILETIME); i++) pathHash = (pathHash ^ t[i]) * 16777619u;
    }
    wchar_t className[64], mutexName[64];
    swprintf(className, 64, L"bitxr_ui_%08x", pathHash);
    swprintf(mutexName, 64, L"Local\\bitxr_ui_%08x", pathHash);
    HANDLE single = nullptr;
    if (screenshot.empty()) {
        single = CreateMutexW(nullptr, TRUE, mutexName);
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            for (int tries = 0; tries < 20; tries++) {  // the first copy may still be creating its window
                if (HWND other = FindWindowW(className, nullptr)) {
                    if (IsIconic(other)) ShowWindow(other, SW_RESTORE);
                    else ShowWindow(other, SW_SHOW);
                    SetForegroundWindow(other);
                    break;
                }
                Sleep(100);
            }
            return 0;
        }
        closeOtherCopies(className);
    }

    WNDCLASSEXW wc = {sizeof(wc), CS_CLASSDC, wndProc, 0, 0, inst, nullptr, LoadCursor(nullptr, IDC_ARROW), nullptr,
                      nullptr, className, nullptr};
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    RegisterClassExW(&wc);
    UINT dpi = GetDpiForSystem();
    g_scale = dpi / 96.0f;
    // Just big enough for the Foveation page, centred in the work area (above the
    // taskbar) and never larger than it.
    RECT wr = {0, 0, (int)S(980), (int)S(674)};
    AdjustWindowRectExForDpi(&wr, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int winW = std::min<int>(wr.right - wr.left, work.right - work.left);
    int winH = std::min<int>(wr.bottom - wr.top, work.bottom - work.top);
    int winX = work.left + (work.right - work.left - winW) / 2, winY = work.top + (work.bottom - work.top - winH) / 2;
    HWND hwnd = CreateWindowW(className, L"BitXR", WS_OVERLAPPEDWINDOW, winX, winY, winW, winH, nullptr, nullptr,
                              inst, nullptr);
    g_scale = GetDpiForWindow(hwnd) / 96.0f;

    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    D3D_FEATURE_LEVEL fl;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 1,
                                             D3D11_SDK_VERSION, &sd, &g_swap, &g_device, &fl, &g_ctx)) &&
        FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 1, D3D11_SDK_VERSION,
                                             &sd, &g_swap, &g_device, &fl, &g_ctx))) {
        MessageBoxW(nullptr, L"Could not start Direct3D 11.", L"BitXR", MB_ICONERROR);
        return 1;
    }
    createRtv();
    ShowWindow(hwnd, screenshot.empty() ? show : SW_SHOWNOACTIVATE);
    // A launcher may ask for a hidden or minimised window (the first ShowWindow
    // then follows its STARTUPINFO, e.g. after SmartScreen's "Run anyway"), and
    // a settings window nobody can see is useless: show it, in front.
    if (screenshot.empty() && (!IsWindowVisible(hwnd) || IsIconic(hwnd))) ShowWindow(hwnd, SW_SHOWNORMAL);
    if (screenshot.empty()) {
        // Windows refuses the focus to an app its user didn't start directly, such as
        // from the installer's last page: at least lift the window above the others.
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SetForegroundWindow(hwnd);
    }
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    applyStyle();
    ImGui::GetStyle().ScaleAllSizes(g_scale);
    loadFonts(g_scale);
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_device.Get(), g_ctx.Get());

    App app;
    app.device = g_device.Get();
    app.page = startPage;
    app.reg = readLayerReg();
    updateSettings(app.reg);
    loadFromDisk(app);
    app.inst = checkInstall(app.reg);
    poll(app);

    int frames = 0;
    bool done = false;
    while (!done) {
        MSG msg;
        // Idle: wait for input, but wake up twice a second to refresh the status
        // (the Push-to-talk page: 30 times, to follow the controllers; the
        // Pacing page with live stats: 4 times).
        const DWORD idleMs = app.pending                                               ? 16
                             : vrsetup::running()                                      ? 50
                             : app.page == Page::kPtt && app.cfg.ptt && app.pttAlive   ? 33
                             : app.page == Page::kPacing && (app.cfg.pacingLive || app.cfg.pacingMaxWaitAuto)         ? 250
                             : app.page == Page::kEye                                  ? 250  // its live status
                                                                                       : 500;
        if (screenshot.empty()) MsgWaitForMultipleObjects(0, nullptr, FALSE, idleMs, QS_ALLINPUT);
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;
        if (g_resizeW) {
            g_rtv.Reset();
            g_swap->ResizeBuffers(0, g_resizeW, g_resizeH, DXGI_FORMAT_UNKNOWN, 0);
            g_resizeW = g_resizeH = 0;
            createRtv();
        }
        poll(app);
        pollPtt(app);
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        if (!screenshot.empty() && scroll != 0 && frames == 1) {
            ImGui::GetIO().AddMousePosEvent(S(700), S(400));
            ImGui::GetIO().AddMouseWheelEvent(0, -scroll);
        }
        const int f = frames - 4;  // after a few frames, so that the windows exist and the scroll is done
        if (!screenshot.empty() && f >= 0 && f / 3 < (int)clicks.size()) {
            // One click every three frames: move, press, release.
            ImGuiIO& io = ImGui::GetIO();
            const ImVec2 c = clicks[f / 3];
            if (f % 3 == 0) io.AddMousePosEvent(c.x, c.y);
            else io.AddMouseButtonEvent(0, f % 3 == 1);
        }
        ImGui::NewFrame();
        drawFrame(app);
        ImGui::Render();
        const float clear[4] = {0.75f, 0.82f, 0.77f, 1.0f};
        g_ctx->OMSetRenderTargets(1, g_rtv.GetAddressOf(), nullptr);
        g_ctx->ClearRenderTargetView(g_rtv.Get(), clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        if (!screenshot.empty() && ++frames == 6 + 3 * (int)clicks.size()) {
            ComPtr<ID3D11Texture2D> back;
            g_swap->GetBuffer(0, IID_PPV_ARGS(&back));
            savePng(back.Get(), screenshot);
            done = true;
        }
        g_swap->Present(1, 0);
    }
    if (app.pending) writeIni(app);
#ifndef BITXR_MSI
    if (app.deleteSelf && !checkInstall(readLayerReg()).installed) removeSelf();
#endif

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    bitxr::vrsetup::shutdown();
    ImGui::DestroyContext();
    DestroyWindow(hwnd);
    return 0;
}
