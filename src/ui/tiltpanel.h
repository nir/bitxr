// The headset setup's panels for controller tilt ([tilt]): one for each controller, side by
// side, with a square and a cross in it that shows the thumbstick position DCS would get;
// below them the range, Reset and Done. Where things are (pixels of the picture), and drawing it.
#pragma once

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace bitxr::tiltpanel {

constexpr int kW = 1500, kH = 960;
constexpr int kPanelW = 710, kPanelH = 800;  // each controller's panel; between them the scene shows
constexpr int kSquare = 480, kSquareY = 100;

enum { kNone = -1, kLess, kMore, kReset, kDone };

inline RECT rectOf(int id) {
    if (id == kLess) return {360, 848, 440, 932};
    if (id == kMore) return {600, 848, 680, 932};
    if (id == kReset) return {810, 848, 1040, 932};
    if (id == kDone) return {1070, 848, 1300, 932};
    return {0, 0, 0, 0};
}

inline int hit(float x, float y) {
    for (int id = 0; id <= kDone; id++) {
        const RECT r = rectOf(id);
        if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return id;
    }
    return kNone;
}

// What the panels show; drawn again when it changes.
struct State {
    struct Hand {
        bool tracked;
        float x, y;  // the thumbstick position: right and forward are +, -1 to 1
        bool justSet;  // its centre, a moment ago
    } hand[2];
    float range;
    int over;  // the control pointed at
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
                   kMuted = RGB(160, 158, 146), kField = RGB(44, 44, 44), kRail = RGB(92, 92, 92), kButton = RGB(56, 56, 56),
                   kOver = RGB(92, 92, 92), kOn = RGB(56, 132, 84), kOnOver = RGB(76, 166, 108), kCross = RGB(255, 255, 255);
    auto box = [&](const RECT& r, COLORREF c, int round) {
        HBRUSH b = CreateSolidBrush(c);
        HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, GetStockObject(NULL_PEN));
        RoundRect(dc, r.left, r.top, r.right + 1, r.bottom + 1, round, round);
        SelectObject(dc, ob), SelectObject(dc, op);
        DeleteObject(b);
    };
    auto text = [&](const wchar_t* t, RECT r, HFONT f, COLORREF c) {
        SelectObject(dc, f);
        SetTextColor(dc, c);
        DrawTextW(dc, t, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    };
    box({0, 0, kW, kH}, kOutside, 0);
    wchar_t w[120];
    for (int h = 0; h < 2; h++) {
        const State::Hand& s = st.hand[h];
        const int x0 = h ? kW - kPanelW : 0, mx = x0 + kPanelW / 2, half = kSquare / 2, my = kSquareY + half;
        box({x0, 0, x0 + kPanelW, kPanelH}, kBack, 28);
        text(h ? L"Right controller" : L"Left controller", {x0, 16, x0 + kPanelW, 86}, big, kText);
        box({mx - half, my - half, mx + half, my + half}, kField, 0);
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
        if (s.justSet) {
            text(L"Centre set", {x0, 668, x0 + kPanelW, 770}, big, kText);
        } else {
            text(L"Hold it as you would in flight, then", {x0, 672, x0 + kPanelW, 718}, tiny, kMuted);
            text(L"pull its trigger to set the centre.", {x0, 718, x0 + kPanelW, 764}, tiny, kMuted);
        }
    }
    box({180, 826, kW - 180, 954}, kBack, 28);
    text(L"Range", {200, 848, 350, 932}, mid, kText);
    swprintf_s(w, L"%.0f\u00B0", st.range);
    text(w, {440, 848, 600, 932}, big, kText);
    auto button = [&](int id, const wchar_t* t, bool on) {
        const RECT r = rectOf(id);
        box(r, on ? (st.over == id ? kOnOver : kOn) : (st.over == id ? kOver : kButton), 20);
        text(t, r, mid, on ? RGB(255, 255, 255) : kText);
    };
    button(kLess, L"\u2212", false), button(kMore, L"+", false);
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
