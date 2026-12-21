#include "fov.h"

#include <windows.h>

#include <cmath>
#include <cstdio>

#include "log.h"

namespace bitxr::fov {

namespace {
std::wstring file() { return dataDir() + L"\\headset_view.txt"; }
}  // namespace

bool readHeadsetView(float deg[2][4]) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, file().c_str(), L"r") || !f) return false;
    int got = 0;
    int e;
    float v[4];
    char line[256];
    while (fgets(line, sizeof(line), f))  // the first line is a comment
        if (sscanf_s(line, "%d %f %f %f %f", &e, &v[0], &v[1], &v[2], &v[3]) == 5 && (e == 0 || e == 1)) {
            for (int k = 0; k < 4; k++) deg[e][k] = v[k];
            got |= 1 << e;
        }
    fclose(f);
    if (got != 3) return false;
    for (int i = 0; i < 2; i++)
        for (int k = 0; k < 4; k++)
            if (!(deg[i][k] > 1 && deg[i][k] < 89)) return false;
    return true;
}

void writeHeadsetView(const float deg[2][4]) {
    float old[2][4];
    if (readHeadsetView(old)) {
        bool same = true;
        for (int i = 0; i < 2; i++)
            for (int k = 0; k < 4; k++) same = same && std::fabs(old[i][k] - deg[i][k]) < 0.01f;
        if (same) return;
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, file().c_str(), L"w") || !f) return;
    fprintf(f, "# The headset's own view as BitXR last saw it: eye, then left, right, up, down in degrees.\n");
    for (int e = 0; e < 2; e++) fprintf(f, "%d %.2f %.2f %.2f %.2f\n", e, deg[e][0], deg[e][1], deg[e][2], deg[e][3]);
    fclose(f);
}

}  // namespace bitxr::fov
