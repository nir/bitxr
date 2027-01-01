// Offline tests of eye tracking: nothing here needs Windows, a GPU, a headset
// or a real OpenXR runtime. This file has the gaze maths, the masks, when the
// rings move, and the settings; eye_openxr_tests.cpp the OpenXR side. They also
// build with g++ or clang on Linux (tests/native/windows.h stands in for the
// real one):
//   g++ -std=c++20 -Itests/native -Isrc -I<OpenXR-SDK>/include tests/eye_tests.cpp tests/eye_openxr_tests.cpp
//       src/eye.cpp src/eye_layer.cpp src/eye_logic.cpp src/eye_mask.cpp src/eye_math.cpp src/eye_settings.cpp
//       src/mask.cpp src/tilt.cpp
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "eye_logic.h"
#include "eye_mask.h"
#include "eye_math.h"
#include "eye_settings.h"
#include "mask.h"
#include "eye_check.h"

using namespace bitxr;

// The layer's log, kept for the checks.
namespace bitxr {
void logf(const char* fmt, ...) {
    char buf[1024];
    va_list a;
    va_start(a, fmt);
    vsnprintf(buf, sizeof(buf), fmt, a);
    va_end(a);
    g_log.emplace_back(buf);
}
}  // namespace bitxr
static const float kD = 3.14159265f / 180.0f;

// ------------------------------------------------------------------ gaze maths
static XrQuaternionf yawQ(float deg) {  // about +Y: positive turns left
    const float a = deg * 3.14159265f / 360.0f;
    return {0, std::sin(a), 0, std::cos(a)};
}

static void gazeMaths() {
    XrQuaternionf id[2] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
    float c[2][2], c2[2][2];
    float fwd[3] = {0, 0, -1};
    CHECK(gazeToCenters(fwd, id, 0, 0, 35, c) && std::abs(c[0][0]) < 1e-6f && std::abs(c[0][1]) < 1e-6f,
          "straight ahead");
    float d[3] = {std::sin(10 * kD) * std::cos(5 * kD), std::sin(5 * kD), -std::cos(10 * kD) * std::cos(5 * kD)};
    gazeToCenters(d, id, 0, 0, 35, c);
    CHECK(std::abs(c[0][0] - std::tan(10 * kD)) < 1e-4f, "yaw tangent %f", c[0][0]);
    CHECK(std::abs(c[0][1] - std::tan(5 * kD) / std::cos(10 * kD)) < 1e-4f, "pitch tangent %f", c[0][1]);
    float d10[3] = {std::sin(10 * kD), 0, -std::cos(10 * kD)};
    gazeToCenters(d10, id, 0, 0, 35, c);
    gazeToCenters(fwd, id, 10, 0, 35, c2);
    CHECK(std::abs(c[0][0] - c2[0][0]) < 1e-5f, "offset_x_deg");
    CHECK(gazeToCenters(fwd, id, 0, 6, 35, c) && c[0][1] > 0 && std::abs(c[0][1] - std::tan(6 * kD)) < 1e-5f, "offset_y_deg: + is up");
    float d60[3] = {std::sin(60 * kD), 0, -std::cos(60 * kD)};
    gazeToCenters(d60, id, 0, 0, 35, c);
    CHECK(std::abs(c[0][0] - std::tan(35 * kD)) < 1e-4f, "max_deg limit %f", c[0][0]);
    for (float up : {60.0f, -60.0f}) {
        const float steep[3] = {0, std::sin(up * kD), -std::cos(up * kD)};
        gazeToCenters(steep, id, 0, 0, 35, c);
        CHECK(std::abs(c[0][1] - std::tan((up > 0 ? 35 : -35) * kD)) < 1e-4f, "max_deg limit up and down: %f", c[0][1]);
    }
    float back[3] = {0, 0, 1};
    CHECK(!gazeToCenters(back, id, 0, 0, 35, c), "gaze behind the head accepted");
    // Displays canted 10 degrees outward: a straight gaze is 10 degrees towards the nose in each eye.
    XrQuaternionf cant[2] = {yawQ(10), yawQ(-10)};
    gazeToCenters(fwd, cant, 0, 0, 35, c);
    CHECK(std::abs(c[0][0] - std::tan(10 * kD)) < 1e-4f, "canted left eye %f", c[0][0]);
    CHECK(std::abs(c[1][0] + std::tan(10 * kD)) < 1e-4f, "canted right eye %f", c[1][0]);
    CHECK(std::abs(angleDeg(fwd, d10) - 10) < 1e-3f, "angleDeg %f", angleDeg(fwd, d10));
    XrQuaternionf q{0.1f, 0.3f, -0.2f, 0.927362f};
    float v[3] = {0.3f, -0.4f, 0.8f}, r[3], b[3];
    rotate(q, v, r);
    rotateInverse(q, r, b);
    CHECK(std::abs(b[0] - v[0]) + std::abs(b[1] - v[1]) + std::abs(b[2] - v[2]) < 1e-5f, "rotate round trip");
}

// ------------------------------------------------------------------ gaze mask
// The exact rings: mask.cpp's fillBinocular with each eye's own centre.
static uint8_t exactRate(VrsRing mode, float dx, float dy, bool coarse) {
    switch (mode) {
        case VrsRing::k1x1: return k1x1;
        case VrsRing::k1x2: return k1x2;
        case VrsRing::k2x1: return k2x1;
        case VrsRing::k2x2: return k2x2;
        case VrsRing::k4x4: return k4x4;
        case VrsRing::k4x2: return k4x2;
        case VrsRing::k2x4: return k2x4;
        default: break;
    }
    const float ax = std::abs(dx), ay = std::abs(dy);
    if (ax >= 2.0f * ay) return coarse ? k4x2 : k2x1;
    if (ay >= 2.0f * ax) return coarse ? k2x4 : k1x2;
    return coarse ? k4x4 : k2x2;
}
static void exactMask(const MaskRings& r, const float tan[2][4], float ipd, const float center[2][2],
                      std::vector<uint8_t>& px, int tw, int th, int w, int h, int kind) {
    px.assign((size_t)tw * th, k1x1);
    const bool doubleWide = kind == kMaskPair;
    const int eyeW = doubleWide ? w / 2 : w;
    const float cosInner = std::cos(r.inner * kD), cosOuter = std::cos(r.outer * kD), cosEdge = std::cos(r.edge * kD);
    const float margin = 0.5f * ipd / r.nearM;
    for (int ty = 0; ty < th; ty++)
        for (int tx = 0; tx < tw; tx++) {
            float x = (tx + 0.5f) * kTile, y = (ty + 0.5f) * kTile;
            const int eye = doubleWide ? (x >= eyeW ? 1 : 0) : kind;
            if (doubleWide) x -= eye * eyeW;
            const float* t = tan[eye];
            const float gx = center[eye][0], gy = center[eye][1];
            const float cn = 1.0f / std::sqrt(1.0f + gx * gx + gy * gy);
            const float dirX = t[0] + (x / eyeW) * (t[1] - t[0]);
            const float dirY = t[2] - (y / h) * (t[2] - t[3]);
            const float s = eye == 0 ? 1.0f : -1.0f;
            float a = s * (dirX - gx);
            a -= std::clamp(a, 0.0f, margin);
            const float dx = s * a, dy = dirY - gy, vx = gx + dx;
            const float c = (vx * gx + dirY * gy + 1.0f) * cn / std::sqrt(vx * vx + dirY * dirY + 1.0f);
            uint8_t rate = exactRate(r.innerRate, dx, dy, false);
            if (c <= cosEdge && r.edge < 90.0f)
                rate = exactRate(r.edgeRate, dx, dy, true);
            else if (c <= cosOuter)
                rate = exactRate(r.farRate, dx, dy, true);
            else if (c <= cosInner)
                rate = exactRate(r.midRate, dx, dy, false);
            px[(size_t)ty * tw + tx] = rate;
        }
}

static void gazeMasks() {
    GazeMaskScratch scratch;
    // With the centre at the fixed one, the gaze mask is the fixed mask (mask.cpp), all three kinds.
    {
        Config c;
        c.vrsCenterX = 3.0f;
        MaskGeometry g;
        const float q3[2][4] = {{-1.147f, 0.699f, 0.744f, -1.100f}, {-0.699f, 1.147f, 0.744f, -1.100f}};
        memcpy(g.tan, q3, sizeof(q3));
        const float center[2][2] = {{std::tan(c.vrsCenterX * kD), std::tan(c.vrsCenterY * kD)},
                                    {std::tan(c.vrsCenterX * kD), std::tan(c.vrsCenterY * kD)}};
        long diff = 0, total = 0;
        for (int kind = 0; kind < 3; kind++) {
            const int w = kind == kMaskPair ? 5600 : 2800, h = 2752, tw = (w + 15) / 16, th = (h + 15) / 16;
            std::vector<uint8_t> fixed, gaze((size_t)tw * th);
            buildMask(c, g, fixed, tw, th, w, h, kind);
            buildGazeMask(ringsOf(c), g.tan, g.ipd, center, gaze.data(), tw, th, w, h, kind, scratch);
            for (size_t i = 0; i < fixed.size(); i++) diff += fixed[i] != gaze[i];
            total += (long)fixed.size();
        }
        printf("gaze mask at the fixed centre vs the fixed mask: %ld of %ld tiles differ\n", diff, total);
        CHECK(diff * 100000 <= total, "the gaze mask at the fixed centre is not the fixed mask (%ld tiles)", diff);
    }
    // Against the exact formula: random rings, rates (radial and stepped-down ones too), views and gazes.
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> U(0, 1);
    long diff = 0, total = 0, worst = 0;
    for (int it = 0; it < 400; it++) {
        MaskRings r;
        r.inner = it % 7 == 0 ? 0.0f : 1 + 60 * U(rng);
        r.outer = it % 5 == 0 ? r.inner : r.inner + 25 * U(rng);
        r.edge = it % 3 == 0 ? 90.0f : std::min(90.0f, r.outer + 30 * U(rng));
        r.nearM = 0.2f + 3 * U(rng);
        r.innerRate = (VrsRing)(rng() % 8);
        r.midRate = (VrsRing)(rng() % 8);
        r.farRate = (VrsRing)(rng() % 8);
        r.edgeRate = (VrsRing)(rng() % 8);
        float tan[2][4], center[2][2];
        const float ipd = 0.055f + 0.02f * U(rng);
        for (int e = 0; e < 2; e++) {
            const float t[4] = {-0.5f - 1.2f * U(rng), 0.5f + 1.2f * U(rng), 0.5f + 1.2f * U(rng), -0.5f - 1.2f * U(rng)};
            for (int i = 0; i < 4; i++) tan[e][i] = t[i];
            center[e][0] = -1.8f + 3.6f * U(rng);
            center[e][1] = -1.8f + 3.6f * U(rng);
        }
        const int w = 200 + (int)(3400 * U(rng)), h = 200 + (int)(3400 * U(rng));
        for (int kind = 0; kind < 3; kind++) {
            const int W = kind == kMaskPair ? 2 * w : w, tw = (W + 15) / 16, th = (h + 15) / 16;
            std::vector<uint8_t> a((size_t)tw * th, 255), b;
            buildGazeMask(r, tan, ipd, center, a.data(), tw, th, W, h, kind, scratch);
            exactMask(r, tan, ipd, center, b, tw, th, W, h, kind);
            long d = 0;
            for (size_t i = 0; i < a.size(); i++) d += a[i] != b[i];
            diff += d;
            worst = std::max(worst, d);
            total += (long)a.size();
        }
    }
    printf("gaze mask vs the exact formula: %ld of %ld tiles differ (at most %ld in one mask)\n", diff, total, worst);
    CHECK(diff * 1000000 <= total && worst <= 2, "the gaze mask differs in too many tiles (%ld, worst %ld)", diff, worst);

    // What you look at, at any distance from 25 cm, is in the full detail area of both eyes
    // (the nose-side stretch covers the eyes' convergence).
    {
        MaskRings r;
        r.inner = 12, r.outer = 20, r.edge = 30;
        const float t[4] = {-1.2f, 1.2f, 1.2f, -1.2f};
        float tan[2][4];
        for (int e = 0; e < 2; e++) memcpy(tan[e], t, sizeof(t));
        const float ipd = 0.063f;
        const XrQuaternionf id[2] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
        for (float dist : {0.25f, 0.35f, 0.6f, 2.0f, 1000.0f})
            for (float yawDeg : {-25.0f, 0.0f, 25.0f}) {
                const float dir[3] = {std::sin(yawDeg * kD), 0, -std::cos(yawDeg * kD)};
                float center[2][2];
                gazeToCenters(dir, id, 0, 0, 35, center);
                for (int e = 0; e < 2; e++) {
                    const float eyeX = (e ? 0.5f : -0.5f) * ipd;
                    const float tx = (dist * dir[0] - eyeX) / (-dist * dir[2]);  // where that eye sees the point
                    const int w = 2800, tw = 175;
                    std::vector<uint8_t> m((size_t)tw * tw);
                    buildGazeMask(r, tan, ipd, center, m.data(), tw, tw, w, w, e, scratch);
                    const int col = (int)((tx - t[0]) / (t[1] - t[0]) * w / 16);
                    CHECK(m[(size_t)(tw / 2) * tw + col] == k1x1, "a point %.2f m away, %.0f deg to the side, is coarse in eye %d",
                          dist, yawDeg, e);
                }
            }
    }

    // Radial rates against ringRate itself, with many tiles exactly where it changes. One ring covers everything.
    for (int ring = 0; ring < 4; ring++) {
        MaskRings r;
        r.inner = ring < 1 ? 89.0f : 0, r.outer = ring < 2 ? 89.0f : 0, r.edge = ring < 3 ? 89.0f : 0;
        r.innerRate = r.midRate = r.farRate = r.edgeRate = VrsRing::kRadial;
        const int n = 64;
        const float one = 1.0f / n, tan[2][4] = {{-1, 1, 1, -1}, {-1, 1, 1, -1}}, center[2][2] = {{one, one}, {one, one}};
        std::vector<uint8_t> px((size_t)n * n);
        buildGazeMask(r, tan, 0, center, px.data(), n, n, n * kTile, n * kTile, 0, scratch);
        int wrong = 0, edges = 0;
        for (int y = 0; y < n; y++)
            for (int x = 0; x < n; x++) {
                const float dx = (2 * x - n) * one, dy = (n - 2 * y - 2) * one;
                if (dx == 0 && dy == 0) continue;  // in every ring
                edges += std::abs(dx) == 2 * std::abs(dy) || std::abs(dy) == 2 * std::abs(dx);
                wrong += px[(size_t)y * n + x] != ringRate(VrsRing::kRadial, dx, dy, ring >= 2);
            }
        CHECK(wrong == 0 && edges > 100, "radial, ring %d: %d tiles wrong, %d on an edge", ring, wrong, edges);
    }

    // drawMask: off, exactly the fixed mask's centre and radii; on, the gaze's, with radii in order.
    {
        Config cfg;
        cfg.vrsCenterX = 3, cfg.vrsCenterY = -8, cfg.vrsInner = 28, cfg.vrsOuter = 50, cfg.vrsEdge = 55;
        MaskGeometry geo;
        std::vector<uint8_t> fixed, px, want;
        const int w = 3328, h = 3000, tw = 208, th = 188;
        for (int kind = 0; kind < 3; kind++) {
            const int W = kind == kMaskPair ? 2 * w : w, TW = kind == kMaskPair ? 2 * tw : tw;
            buildMask(cfg, geo, fixed, TW, th, W, h, kind);
            drawMask(ringsOf(cfg), GazeRings{}, geo, px, W, h, kind, scratch);
            long d = px.size() == fixed.size() ? 0 : 1000;
            for (size_t i = 0; i < std::min(px.size(), fixed.size()); i++) d += px[i] != fixed[i];
            CHECK(d <= 2, "gaze off: %ld tiles differ from the fixed mask (kind %d)", d, kind);
            GazeRings g{true, {{0.2f, 0.1f}, {0.15f, 0.1f}}, 40, 20, -1};
            MaskRings r = ringsOf(cfg);
            r.inner = r.outer = 40;  // outer below inner counts as inner; edge stays the mask's own
            drawMask(ringsOf(cfg), g, geo, px, W, h, kind, scratch);
            want.assign(px.size(), 255);
            buildGazeMask(r, geo.tan, geo.ipd, g.center, want.data(), TW, th, W, h, kind, scratch);
            CHECK(px == want && px != fixed, "gaze on: centre and radii (kind %d)", kind);
            g.outer = 60;  // past the mask's own edge, which then counts as 60
            r.outer = r.edge = 60;
            drawMask(ringsOf(cfg), g, geo, px, W, h, kind, scratch);
            buildGazeMask(r, geo.tan, geo.ipd, g.center, want.data(), TW, th, W, h, kind, scratch);
            CHECK(px == want, "gaze on: an outer radius past the edge (kind %d)", kind);
        }
    }

    // What one ring move costs, for the docs: DCS's own case (geometry only) and every mask there is.
    for (const bool radial : {false, true})
        for (const bool all : {false, true}) {
            MaskRings r;
            if (radial) r.midRate = r.farRate = r.edgeRate = VrsRing::kRadial;
            GazeRings g{true, {}, -1, -1, -1};
            std::vector<uint8_t> px;
            std::vector<double> ms;
            const int size = 3328;
            size_t sink = 0;
            for (int i = 0; i < 1000; i++) {
                g.center[0][0] = g.center[1][0] = -0.5f + 0.001f * i;
                const auto t0 = std::chrono::steady_clock::now();
                for (int e = 0; e < 2; e++) {
                    drawMask(r, g, MaskGeometry(), px, size, size, e, scratch);
                    if (all) drawMask(r, g, MaskGeometry(), px, size / 2, size / 2, e, scratch);
                    if (all) drawMask(r, g, MaskGeometry(), px, size * 2 / 3, size * 2 / 3, e, scratch);
                    sink += px[5];
                }
                ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            }
            std::sort(ms.begin(), ms.end());
            printf("one ring move at %dx%d per eye, %s rates, %s: %.3f ms%s\n", size, size, radial ? "radial" : "fixed",
                   all ? "geometry, SSAO and water" : "geometry", ms[ms.size() / 2], sink == (size_t)-1 ? "." : "");
        }
}

// ------------------------------------------------------------------ decisions
static void ringMoves() {
    EyeSettings s;  // min_move 1, every 2 frames, jump 5, hold 400
    eye::GazeFilter f;
    auto dir = [](float yawDeg, float* d) {
        d[0] = std::sin(yawDeg * kD), d[1] = 0, d[2] = -std::cos(yawDeg * kD);
    };
    float d[3];
    dir(0, d);
    uint64_t t = 1000;
    CHECK(!f.step(s, false, d, t) && !f.following(), "no gaze yet: nothing");
    CHECK(f.step(s, true, d, t += 14) && f.following(), "first gaze moves the rings");
    dir(0.5f, d);
    CHECK(!f.step(s, true, d, t += 14), "0.5 deg: below min_move");
    dir(1.5f, d);
    CHECK(f.step(s, true, d, t += 14), "1.5 deg after 2 frames: moves");
    dir(3.0f, d);
    CHECK(!f.step(s, true, d, t += 14), "1.5 deg more the very next frame: capped");
    dir(4.5f, d);
    CHECK(f.step(s, true, d, t += 14), "the frame after: moves, to the newest gaze");
    CHECK(angleDeg(f.dir(), d) < 0.05f, "the rings are at the newest gaze");
    dir(12.0f, d);
    CHECK(f.step(s, true, d, t += 14), "a 7.5 deg jump moves at once, cap or not");
    // A head turn with the eyes on a target: 1.4 deg a frame. Every 2nd frame moves.
    int moves = 0;
    for (int i = 1; i <= 100; i++) {
        dir(12.0f + 1.4f * i, d);
        moves += f.step(s, true, d, t += 14);
    }
    CHECK(moves == 50, "head turn: %d moves in 100 frames, expected 50", moves);
    s.updateEvery = 1;
    moves = 0;
    for (int i = 1; i <= 100; i++) {
        dir(152.0f - 1.4f * i, d);
        moves += f.step(s, true, d, t += 14);
    }
    CHECK(moves == 100, "update_every_frames=1: %d moves in 100 frames", moves);
    s.updateEvery = 2;
    // Blink: held for hold_ms, then the fixed rings, then back with the first gaze.
    dir(10, d);
    f.step(s, true, d, t += 14);
    for (int ms = 14; ms < 400; ms += 14) CHECK(!f.step(s, false, d, t + ms), "held at %d ms", ms);
    CHECK(f.following(), "a blink must not let go");
    CHECK(!f.step(s, false, d, t + 400) && !f.following(), "fixed rings after hold_ms");
    CHECK(f.step(s, true, d, t += 600), "back with the first valid gaze");
    // hold_ms=0: the very frame the gaze is lost.
    s.holdMs = 0;
    CHECK(!f.step(s, false, d, t) && !f.following(), "hold_ms=0 falls back at once");
    s.holdMs = 400;
    f.step(s, true, d, t += 14);
    // Settings changed: the next gaze moves the rings though it hasn't moved.
    CHECK(!f.step(s, true, d, t += 14), "unchanged gaze: nothing");
    f.settingsChanged();
    CHECK(f.step(s, true, d, t += 14), "settings changed: moves");
}

static void appCalls() {
    using W = eye::CallWatch;
    W w;
    int notes = 0;
    for (int i = 1; i <= 1000; i++) {
        const W::Note n = w.frame();
        CHECK((n == W::kNoAttach) == (i == W::kFrames), "no attach: said at frame %d", i);
        notes += n != W::kNothing;
    }
    CHECK(notes == 1, "no attach: said once");
    w.reset();
    for (int i = 0; i < 50; i++) w.frame();
    w.attached();
    notes = 0;
    for (int i = 1; i <= 1000; i++) {
        const W::Note n = w.frame();
        CHECK((n == W::kNoSync) == (i == W::kFrames), "attached, never synced: said %d frames after the attach", i);
        notes += n != W::kNothing;
    }
    CHECK(notes == 1 && !w.syncing(), "never synced: said once");
    // Syncing every frame: nothing. Then it stops: said again, at most three times in all.
    w.reset();
    w.attached();
    for (int i = 0; i < 2000; i++) {
        w.synced();
        CHECK(w.frame() == W::kNothing && w.syncing(), "syncing: nothing to say");
    }
    notes = 0;
    for (int round = 0; round < 5; round++) {
        for (int i = 0; i < 400; i++) notes += w.frame() == W::kNoSync;
        w.synced();
    }
    CHECK(notes == 3, "stopped syncing %d times said, expected 3", notes);
}

static void settings() {
    using Keys = std::map<std::string, std::string>;
    auto parse = [](const Keys& k) {
        g_log.clear();
        return parseEyeSettings([&](const char* key) { return k.count(key) ? k.at(key) : std::string(); });
    };
    CHECK(parse({}) == EyeSettings() && g_log.empty(), "no file: the defaults");
    EyeSettings s;
    s.tracking = true;
    s.inner = 12, s.outer = 20, s.edge = 30;
    s.minMove = 1.5f, s.holdMs = 250, s.offsetX = -2.5f, s.offsetY = 1, s.maxDeg = 40;
    s.updateEvery = 3, s.jumpDeg = 8;
    for (const EyeSettings& want : {s, EyeSettings()}) {
        Keys k;
        for (const auto& [key, value] : eyeSettingsKeys(want)) k[key] = value;
        CHECK(k.size() == 11 && parse(k) == want && g_log.empty(), "write then read changes the settings");
    }
    // On only for a plain 1; anything unclear is off, and said.
    for (const char* on : {"1", " 1 ", "1 ; on", "1# on"})
        CHECK(parse({{"tracking", on}}).tracking && g_log.empty(), "tracking=%s must be on", on);
    for (const char* off : {"0", "0 ; off", "0;off", "", " ; nothing"}) CHECK(!parse({{"tracking", off}}).tracking && g_log.empty(), "tracking=%s must be off", off);
    for (const char* odd : {"off", "false", "no", "on", "2", "01", "1 0"})
        CHECK(!parse({{"tracking", odd}}).tracking && g_log.size() == 1, "tracking=%s must be off, and said", odd);
    // Numbers: a comment and a + are fine, nonsense is the default and said, too much is cut.
    const EyeSettings good = parse({{"inner_deg", "12.5 ; small"}, {"offset_x_deg", "+3"}, {"max_deg", "1e9"}, {"update_every_frames", "0"}});
    CHECK(good.inner == 12.5f && good.offsetX == 3 && good.maxDeg == 60 && good.updateEvery == 1 && g_log.empty(), "numbers");
    const EyeSettings bad = parse({{"inner_deg", "auto"}, {"min_move_deg", "nan"}, {"hold_ms", "inf"}, {"offset_x_deg", "3,5"}, {"jump_deg", "12abc"}, {"max_deg", "+"}});
    CHECK(bad == EyeSettings() && g_log.size() == 6, "not numbers: the defaults, %zu lines", g_log.size());
}

int main() {
    gazeMaths();
    gazeMasks();
    ringMoves();
    appCalls();
    settings();
    openxrTests();
    printf(g_failures ? "%d FAILURE(S)\n" : "ALL CHECKS PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
