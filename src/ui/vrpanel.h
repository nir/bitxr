// The headset setup's floating panel: the field of view in numbers, the page's five sliders and
// two switches, Reset and Done. Where things are (pixels of its picture), and drawing it.
#pragma once

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "config.h"
#include "fov.h"

namespace bitxr::vrpanel {

constexpr int kW = 1024, kH = 970;

// What can be pointed at. A slider's track, its - and its +: kTrack + k, kLess + k, kMore + k.
enum { kNone = -1, kTrack = 0, kLess = 5, kMore = 10, kLineSwitch = 15, kSoftSwitch, kReset, kDone };

constexpr int kRowY = 160, kRowH = 110;
constexpr int kTrackX0 = 150, kTrackX1 = kW - 150;

inline RECT rectOf(int id) {
    if (id >= kTrack && id < kLess) {
        const int y = kRowY + (id - kTrack) * kRowH;
        return {kTrackX0 - 24, y + 46, kTrackX1 + 24, y + 106};
    }
    if (id >= kLess && id < kMore) {
        const int y = kRowY + (id - kLess) * kRowH;
        return {30, y + 48, 110, y + 104};
    }
    if (id >= kMore && id < kLineSwitch) {
        const int y = kRowY + (id - kMore) * kRowH;
        return {kW - 110, y + 48, kW - 30, y + 104};
    }
    if (id == kLineSwitch) return {30, 722, 500, 796};
    if (id == kSoftSwitch) return {524, 722, kW - 30, 796};
    if (id == kReset) return {30, 870, 300, 950};
    if (id == kDone) return {kW - 300, 870, kW - 30, 950};
    return {0, 0, 0, 0};
}

inline int hit(float x, float y) {
    for (int id = 0; id <= kDone; id++) {
        const RECT r = rectOf(id);
        if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return id;
    }
    return kNone;
}

// The slider's value where x is on its track, in its steps.
inline float valueAt(float x, float lo, float hi, float step) {
    const float t = std::clamp((x - kTrackX0) / float(kTrackX1 - kTrackX0), 0.0f, 1.0f);
    return std::clamp(std::round((lo + t * (hi - lo)) / step) * step, lo, hi);
}

// What the panel shows; drawn again when it changes.
struct State {
    fov::Shape s, m;  // the sliders, and the headset's largest
    float wide, high, both, pctW, pctH;  // what you get
    bool line, soft;
    int over;  // the control pointed at, or held
};

// The picture, RGBA, kW x kH.
inline void draw(const State& st, std::vector<uint32_t>& out) {
    out.assign(size_t(kW) * kH, 0xFF181818u);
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
    HFONT big = makeFont(58), mid = makeFont(32), tiny = makeFont(30);
    HGDIOBJ oldFont = SelectObject(dc, mid);
    SetBkMode(dc, TRANSPARENT);
    const COLORREF kBack = RGB(24, 24, 24), kText = RGB(228, 224, 204), kMuted = RGB(160, 158, 146), kRail = RGB(70, 70, 70),
                   kButton = RGB(56, 56, 56), kOver = RGB(92, 92, 92), kOn = RGB(56, 132, 84), kOnOver = RGB(76, 166, 108);
    auto box = [&](const RECT& r, COLORREF c, int round) {
        HBRUSH b = CreateSolidBrush(c);
        HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, GetStockObject(NULL_PEN));
        RoundRect(dc, r.left, r.top, r.right + 1, r.bottom + 1, round, round);
        SelectObject(dc, ob), SelectObject(dc, op);
        DeleteObject(b);
    };
    auto text = [&](const wchar_t* t, RECT r, HFONT f, COLORREF c, UINT align) {
        SelectObject(dc, f);
        SetTextColor(dc, c);
        DrawTextW(dc, t, -1, &r, align | DT_VCENTER | DT_SINGLELINE);
    };
    box({0, 0, kW - 1, kH - 1}, kBack, 0);
    wchar_t w[160];
    swprintf_s(w, L"%.1f\u00B0 wide \u00D7 %.1f\u00B0 high", st.wide, st.high);
    text(w, {0, 16, kW, 90}, big, kText, DT_CENTER);
    swprintf_s(w, L"%.1f\u00B0 seen by both eyes  \u00B7  %.0f%% \u00D7 %.0f%% of the full view", st.both, st.pctW, st.pctH);
    text(w, {0, 92, kW, 140}, tiny, kMuted, DT_CENTER);

    static const wchar_t* names[5] = {L"Horizontal field of view", L"Binocular overlap", L"Vertical field of view",
                                      L"Vertical offset", L"Horizontal offset"};
    const float values[5] = {st.s.h, st.s.overlap, st.s.v, st.s.offV, st.s.offH};
    for (int k = 0; k < 5; k++) {
        const int y = kRowY + k * kRowH;
        float lo, hi, step;
        fov::range(k, st.s, st.m, lo, hi, step);
        const float v = std::clamp(values[k], lo, hi);
        text(names[k], {30, y, 700, y + 46}, mid, kText, DT_LEFT);
        swprintf_s(w, k < 3 ? L"%.1f\u00B0" : L"%+.2f\u00B0", v);
        text(w, {700, y, kW - 30, y + 46}, mid, kText, DT_RIGHT);
        const int tx = kTrackX0 + (int)std::lround((hi > lo ? (v - lo) / (hi - lo) : 1) * (kTrackX1 - kTrackX0));
        const int cy = y + 76;
        box({kTrackX0, cy - 6, kTrackX1, cy + 6}, kRail, 12);
        // The offsets fill from their zero, the sizes from the left.
        const int from = k < 3 ? kTrackX0 : (kTrackX0 + kTrackX1) / 2;
        box({std::min(from, tx), cy - 6, std::max(from, tx), cy + 6}, kOn, 12);
        box({tx - 20, cy - 26, tx + 20, cy + 26}, st.over == kTrack + k ? RGB(255, 255, 255) : kText, 40);
        for (int side = 0; side < 2; side++) {
            const int id = (side ? kMore : kLess) + k;
            const RECT r = rectOf(id);
            box(r, st.over == id ? kOver : kButton, 16);
            text(side ? L"+" : L"\u2212", r, mid, kText, DT_CENTER);
        }
    }
    auto toggle = [&](int id, const wchar_t* name, bool on) {
        const RECT r = rectOf(id);
        box(r, on ? (st.over == id ? kOnOver : kOn) : (st.over == id ? kOver : kButton), 20);
        swprintf_s(w, L"%s: %s", name, on ? L"On" : L"Off");
        text(w, r, mid, kText, DT_CENTER);
    };
    toggle(kLineSwitch, L"Yellow edge line", st.line);
    toggle(kSoftSwitch, L"Soft edges", st.soft);
    text(L"Point, then pull the trigger. Close one eye to check one side.", {0, 814, kW, 858}, tiny, kMuted, DT_CENTER);
    box(rectOf(kReset), st.over == kReset ? kOver : kButton, 20);
    text(L"Reset", rectOf(kReset), mid, kText, DT_CENTER);
    box(rectOf(kDone), st.over == kDone ? kOnOver : kOn, 20);
    text(L"Done", rectOf(kDone), mid, RGB(255, 255, 255), DT_CENTER);

    GdiFlush();
    const uint32_t* p = (const uint32_t*)bits;  // BGRA
    for (size_t i = 0; i < out.size(); i++)
        out[i] = 0xFF000000u | ((p[i] & 0xff) << 16) | (p[i] & 0xff00) | ((p[i] >> 16) & 0xff);
    SelectObject(dc, oldFont);
    DeleteObject(big), DeleteObject(mid), DeleteObject(tiny);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

}  // namespace bitxr::vrpanel
