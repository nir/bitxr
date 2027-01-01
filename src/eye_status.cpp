#include "eye_status.h"

#include <windows.h>

#include <utility>

#include "log.h"

namespace bitxr {
namespace {

const wchar_t* blockName() {
    static wchar_t name[128];
    // Another name for the tests, so they don't touch the real one.
    if (!name[0] && !GetEnvironmentVariableW(L"BITXR_EYE_NAME", name, 128)) wcscpy_s(name, L"Local\\BitXR.Eye.v1");
    return name;
}

struct Block {
    volatile LONG valid;
    EyeStatus s;
};

Block* g_block = nullptr;  // the layer's; stays while the process runs

}  // namespace

void publishEyeStatus(const EyeStatus& s) {
    static bool tried = false;
    if (!std::exchange(tried, true)) {
        HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Block), blockName());
        g_block = h ? static_cast<Block*>(MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, sizeof(Block))) : nullptr;
        if (!g_block) logf("eye: no shared memory (error %lu); the settings app can't show the status", GetLastError());
    }
    if (!g_block) return;
    g_block->s = s;
    InterlockedExchange(&g_block->valid, 1);
}

void withdrawEyeStatus() {
    if (g_block) InterlockedExchange(&g_block->valid, 0);
}

bool readEyeStatus(EyeStatus& s) {
    // Opened each time: a block held open would outlive a crashed app.
    HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, blockName());
    if (!h) return false;
    const auto* b = static_cast<const Block*>(MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(Block)));
    const bool ok = b && b->valid;
    if (ok) s = b->s;
    if (b) UnmapViewOfFile(b);
    CloseHandle(h);
    return ok;
}

}  // namespace bitxr
