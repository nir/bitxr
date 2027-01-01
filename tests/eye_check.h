#pragma once
// Shared by the offline eye tracking tests: failures are counted, and the log is kept for the checks.
#include <cstdio>
#include <string>
#include <vector>

inline int g_failures = 0;
#define CHECK(c, ...)                                            \
    do {                                                         \
        if (!(c)) {                                              \
            g_failures++;                                        \
            printf("FAIL %s line %d: ", __FILE__, __LINE__);     \
            printf(__VA_ARGS__);                                 \
            printf("\n");                                        \
        }                                                        \
    } while (0)

inline std::vector<std::string> g_log;  // logf's lines
inline int logged(const char* part) {
    int n = 0;
    for (const std::string& l : g_log) n += l.find(part) != std::string::npos;
    return n;
}

void openxrTests();  // eye_openxr_tests.cpp
