// The headset setup's panels for controller tilt ([tilt]): one for each controller, side by
// side, with a square and a cross in it that shows the thumbstick position DCS would get;
// a button that switches between its tilt and its real thumbstick;
// below them, on a bar, the sliders, Reset and Done. Where things are (pixels of the picture), and drawing it.
#pragma once

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace bitxr::tiltpanel {

constexpr int kW = 1500, kH = 1454;
constexpr int kPanelW = 710, kPanelH = 890;  // each controller's panel; between them the scene shows
constexpr int kSquare = 480, kSquareY = 100;

// The sliders: for both controllers, and a dead zone for each real thumbstick.
struct Slider {
    const wchar_t* name;
    float lo, hi, step;
    const wchar_t* unit;
};
constexpr int kSliders = 4;
constexpr Slider kSlider[kSliders] = {
    {L"Tilt range", 5, 90, 1, L"\u00B0"}, {L"Dampening", 0, 200, 10, L" ms"}, {L"Left dead zone", 0, 50, 1, L"%"},
    {L"Right dead zone", 0, 50, 1, L"%"}};
constexpr int kLeftDeadZone = 2;  // the right one follows
constexpr int kRowY = 936, kRowH = 94, kTrackX0 = 596, kTrackX1 = 1024;

// What can be pointed at. A slider's track, its - and its +: kTrack + k, kLess + k, kMore + k.
// kMode + hand: tilt or thumbstick.
// kBar: the bar itself, where a pull of the trigger does nothing.
enum { kNone = -1, kTrack = 0, kLess = kSliders, kMore = 2 * kSliders, kReset = 3 * kSliders, kDone, kMode, kBar = kMode + 2 };

inline RECT rectOf(int id) {
    if (id >= kTrack && id < kLess) {
        const int y = kRowY + (id - kTrack) * kRowH;
        return {kTrackX0 - 24, y, kTrackX1 + 24, y + 76};
    }
    if (id >= kLess && id < kReset) {
        const int y = kRowY + (id - kLess) % kSliders * kRowH, x = id < kMore ? 486 : 1056;
        return {x, y + 4, x + 74, y + 72};
    }
    if (id == kReset) return {490, 1330, 730, 1418};
    if (id == kDone) return {770, 1330, 1010, 1418};
    if (id == kMode || id == kMode + 1) {
        const int mx = (id == kMode ? 0 : kW - kPanelW) + kPanelW / 2;
        return {mx - 240, 660, mx + 240, 736};
    }
    if (id == kBar) return {180, 916, kW - 180, 1440};
    return {0, 0, 0, 0};
}

inline int hit(float x, float y) {
    for (int id = 0; id <= kBar; id++) {  // the bar last: the others are on it
        const RECT r = rectOf(id);
        if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return id;
    }
    return kNone;
}

// The slider's value where x is on its track, in its steps.
inline float valueAt(int k, float x) {
    const Slider& s = kSlider[k];
    const float t = std::clamp((x - kTrackX0) / float(kTrackX1 - kTrackX0), 0.0f, 1.0f);
    return std::clamp(std::round((s.lo + t * (s.hi - s.lo)) / s.step) * s.step, s.lo, s.hi);
}

// What the panels show; drawn again when it changes.
struct State {
    struct Hand {
        bool tracked;
        float x, y;  // the thumbstick position: right and forward are +, -1 to 1
        bool justSet;  // its centre, a moment ago
        bool useStick;  // the real thumbstick, not the tilt
    } hand[2];
    float value[kSliders];
    int over;  // the control pointed at, or held
};

// The picture, RGBA, kW x kH; alpha 0 outside the panels.
inline void draw(const State& st, std::vector<uint32_t>& out) {
    out.assign(size_t(kW) * kH, 0);
    HDC dc = CreateCompatibleDC(nullptr);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), kW, -kH, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP bmp = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!bmp) {
        if (dc) DeleteDC(dc);
        return;
    }
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    auto makeFont = [](int h) {
        return CreateFontW(-h, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    };
    HFONT big = makeFont(44), mid = makeFont(34), tiny = makeFont(30);
    HGDIOBJ oldFont = SelectObject(dc, mid);
    SetBkMode(dc, TRANSPARENT);
    // Outside is a hair off the panels' colour, so that smoothing leaves no coloured rim.
    const COLORREF kOutside = RGB(24, 24, 23), kBack = RGB(24, 24, 24), kText = RGB(228, 224, 204),
                   kMuted = RGB(160, 158, 146), kField = RGB(44, 44, 44), kRail = RGB(110, 110, 110), kBand = RGB(66, 66, 66), kButton = RGB(56, 56, 56),
                   kOver = RGB(92, 92, 92), kOn = RGB(56, 132, 84), kOnOver = RGB(76, 166, 108), kCross = RGB(255, 255, 255);
    auto box = [&](const RECT& r, COLORREF c, int round) {
        HBRUSH b = CreateSolidBrush(c);
        HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, GetStockObject(NULL_PEN));
        RoundRect(dc, r.left, r.top, r.right + 1, r.bottom + 1, round, round);
        SelectObject(dc, ob), SelectObject(dc, op);
        DeleteObject(b);
    };
    auto text = [&](const wchar_t* t, RECT r, HFONT f, COLORREF c, UINT align = DT_CENTER) {
        SelectObject(dc, f);
        SetTextColor(dc, c);
        DrawTextW(dc, t, -1, &r, align | DT_VCENTER | DT_SINGLELINE);
    };
    box({0, 0, kW, kH}, kOutside, 0);
    wchar_t w[120];
    for (int h = 0; h < 2; h++) {
        const State::Hand& s = st.hand[h];
        const int x0 = h ? kW - kPanelW : 0, mx = x0 + kPanelW / 2, half = kSquare / 2, my = kSquareY + half;
        box({x0, 0, x0 + kPanelW, kPanelH}, kBack, 28);
        text(h ? L"Right controller" : L"Left controller", {x0, 16, x0 + kPanelW, 86}, big, kText);
        box({mx - half, my - half, mx + half, my + half}, kField, 0);
        if (s.useStick && st.value[kLeftDeadZone + h] > 0) {  // as far as the thumbstick may be off with the cross still on the line
            const int d = (int)std::lround(std::min(st.value[kLeftDeadZone + h] / 100, 1.0f) * half);
            box({mx - half, my - d, mx + half, my + d}, kBand, 0);
            box({mx - d, my - half, mx + d, my + half}, kBand, 0);
        }
        box({mx - half, my - 1, mx + half, my + 1}, kRail, 0);
        box({mx - 1, my - half, mx + 1, my + half}, kRail, 0);
        if (s.tracked) {
            const int arm = 34, cx = mx + (int)std::lround(s.x * half), cy = my - (int)std::lround(s.y * half);
            box({cx - arm, cy - 5, cx + arm, cy + 5}, kCross, 0);
            box({cx - 5, cy - arm, cx + 5, cy + arm}, kCross, 0);
            swprintf_s(w, L"Left/right %+.0f%%   Forward/back %+.0f%%", std::round(s.x * 100) + 0.0f, std::round(s.y * 100) + 0.0f);
        } else {
            swprintf_s(w, L"Not tracked");
        }
        text(w, {x0, 596, x0 + kPanelW, 650}, tiny, kText);
        const RECT m = rectOf(kMode + h);
        box(m, st.over == kMode + h ? kOver : kButton, 20);
        const RECT halves[2] = {{m.left, m.top, mx, m.bottom}, {mx, m.top, m.right, m.bottom}};
        box(halves[!s.useStick], st.over == kMode + h ? kOnOver : kOn, 20);
        text(L"Tilt", halves[1], mid, s.useStick ? kMuted : RGB(255, 255, 255));
        text(L"Thumbstick", halves[0], mid, s.useStick ? RGB(255, 255, 255) : kMuted);
        if (s.justSet) {
            text(L"Centre set", {x0, 754, x0 + kPanelW, 850}, big, kText);
        } else {
            text(s.useStick ? L"If the cross moves by itself, raise" : L"Hold it as you would in flight, then", {x0, 756, x0 + kPanelW, 802}, tiny, kMuted);
            text(s.useStick ? L"its dead zone below." : L"pull its trigger to set the centre.", {x0, 802, x0 + kPanelW, 848}, tiny, kMuted);
        }
    }
    box(rectOf(kBar), kBack, 28);
    auto button = [&](int id, const wchar_t* t, bool on) {
        const RECT r = rectOf(id);
        box(r, on ? (st.over == id ? kOnOver : kOn) : (st.over == id ? kOver : kButton), 20);
        text(t, r, mid, on ? RGB(255, 255, 255) : kText);
    };
    for (int k = 0; k < kSliders; k++) {
        const Slider& s = kSlider[k];
        const int y = kRowY + k * kRowH, cy = y + 38;
        const float v = std::clamp(st.value[k], s.lo, s.hi);
        text(s.name, {216, y, 484, y + 76}, mid, kText, DT_LEFT);
        button(kLess + k, L"\u2212", false), button(kMore + k, L"+", false);
        const int tx = kTrackX0 + (int)std::lround((v - s.lo) / (s.hi - s.lo) * (kTrackX1 - kTrackX0));
        box({kTrackX0, cy - 6, kTrackX1, cy + 6}, RGB(70, 70, 70), 12);
        box({kTrackX0, cy - 6, tx, cy + 6}, kOn, 12);
        box({tx - 20, cy - 26, tx + 20, cy + 26}, st.over == kTrack + k ? RGB(255, 255, 255) : kText, 40);
        if (v <= 0) swprintf_s(w, L"Off");
        else swprintf_s(w, L"%.0f%s", v, s.unit);
        text(w, {1130, y, kW - 206, y + 76}, mid, kText, DT_RIGHT);
    }
    button(kReset, L"Reset", false), button(kDone, L"Done", true);

    GdiFlush();
    const uint32_t* p = (const uint32_t*)bits;  // BGRA
    for (size_t i = 0; i < out.size(); i++) {
        const uint32_t c = p[i] & 0xffffff;
        out[i] = (c == 0x181817 ? 0 : 0xFF000000u) | ((c & 0xff) << 16) | (c & 0xff00) | (c >> 16);
    }
    SelectObject(dc, oldFont);
    DeleteObject(big), DeleteObject(mid), DeleteObject(tiny);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

}  // namespace bitxr::tiltpanel
