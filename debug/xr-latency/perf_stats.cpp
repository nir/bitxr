#include "perf_stats.h"

#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <cstring>
#include <string>

#include "log.h"

namespace bitxr {
namespace {

using GetPerfStats = int32_t (*)(void* session, PerfStats* out);
GetPerfStats g_real = nullptr;
std::atomic<void (*)(int32_t, const PerfStats&)> g_got{nullptr};
void** g_slot = nullptr;  // in the runtime's data
HMODULE g_runtime = nullptr;

int32_t ours(void* session, PerfStats* out) {
    const int32_t r = g_real(session, out);
    if (auto got = g_got.load(); got && out) got(r, *out);
    return r;
}

std::string nameOf(HMODULE m) {
    char p[MAX_PATH] = "";
    GetModuleFileNameA(m, p, sizeof(p));
    const char* slash = strrchr(p, '\\');
    std::string s = slash ? slash + 1 : p;
    for (char& c : s) c = char(tolower(static_cast<unsigned char>(c)));
    return s;
}

// The one place in the module's own writable data that holds that address; null = none, or more than one.
void** slotOf(HMODULE m, void* address, int& found) {
    auto* base = reinterpret_cast<uint8_t*>(m);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto* s = IMAGE_FIRST_SECTION(nt);
    void** at = nullptr;
    found = 0;
    for (int k = 0; k < nt->FileHeader.NumberOfSections; k++) {
        if (!(s[k].Characteristics & IMAGE_SCN_MEM_WRITE) || s[k].Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        auto** p = reinterpret_cast<void**>(base + s[k].VirtualAddress);
        for (size_t i = 0; i < s[k].Misc.VirtualSize / sizeof(void*); i++) {
            // A page may be protected by now.
            if (i % 512 == 0) {
                MEMORY_BASIC_INFORMATION b;
                if (!VirtualQuery(p + i, &b, sizeof(b)) || b.State != MEM_COMMIT || !(b.Protect & (PAGE_READWRITE | PAGE_WRITECOPY))) {
                    i += 511;
                    continue;
                }
            }
            if (p[i] == address) at = p + i, found++;
        }
    }
    return found == 1 ? at : nullptr;
}

}  // namespace

bool listenPerfStats(void (*got)(int32_t, const PerfStats&)) {
    if (g_slot) {
        g_got = got;
        return true;
    }
    HMODULE all[1024];
    DWORD size = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), all, sizeof(all), &size)) return false;
    char want[64] = "virtualdesktop-openxr.dll";
    GetEnvironmentVariableA("XRLAT_RUNTIME", want, sizeof(want));  // for test.exe
    HMODULE ovr = nullptr, runtime = nullptr;
    for (DWORD k = 0; k < size / sizeof(HMODULE) && k < 1024; k++) {
        const std::string n = nameOf(all[k]);
        if (n.find("libovrrt64") != std::string::npos && GetProcAddress(all[k], "ovr_GetPerfStats")) ovr = all[k];
        if (n == want) runtime = all[k];
    }
    if (!ovr || !runtime) {
        logf("perf stats: %s not loaded", runtime ? "Virtual Desktop's LibOVR" : want);
        return false;
    }
    void* address = reinterpret_cast<void*>(GetProcAddress(ovr, "ovr_GetPerfStats"));
    int found = 0;
    void** slot = slotOf(runtime, address, found);
    if (!slot) {
        logf("perf stats: the runtime holds the function's address in %d places, not one; not listening", found);
        return false;
    }
    g_real = reinterpret_cast<GetPerfStats>(address);
    g_got = got;
    g_slot = slot;
    g_runtime = runtime;
    InterlockedExchangePointer(slot, reinterpret_cast<void*>(&ours));
    logf("perf stats: listening to %s", nameOf(ovr).c_str());
    return true;
}

void stopPerfStats() {
    g_got = nullptr;
    if (!g_slot) return;
    // Only if the runtime is still there: it may have been unloaded.
    HMODULE now = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<const char*>(g_slot), &now)) {
        if (now == g_runtime) InterlockedCompareExchangePointer(g_slot, reinterpret_cast<void*>(g_real), reinterpret_cast<void*>(&ours));
        FreeLibrary(now);
    }
    g_slot = nullptr;
    g_runtime = nullptr;
}

}  // namespace bitxr
