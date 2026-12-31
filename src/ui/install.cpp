#include "install.h"

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "config.h"
#include "ini_merge.h"
#include "log.h"
#include "payload.h"

using Microsoft::WRL::ComPtr;

// The MSI variant (BITXR_MSI) has none of the code that installs, updates or
// uninstalls: Windows Installer does that.
namespace bitxr {
namespace {

std::wstring env(const wchar_t* name) {
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(name, buf, MAX_PATH);
    return n > 0 && n < MAX_PATH ? std::wstring(buf) : std::wstring();
}

bool sandboxed() { return !env(L"BITXR_UI_SANDBOX").empty(); }

#ifndef BITXR_MSI
std::wstring uninstallKey(const wchar_t* name = L"BitXR") {
    return std::wstring(sandboxed() ? L"Software\\bitxr-ui-test\\Uninstall\\"
                                    : L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\") +
           name;
}

std::wstring layerDir() { return installDir() + L"\\layer"; }
#endif
std::wstring installedExe() { return installDir() + L"\\BitXR.exe"; }

std::wstring parentDir(const std::wstring& path);

#ifndef BITXR_MSI
std::wstring startMenuLink(const wchar_t* name = L"BitXR") {
    if (sandboxed()) return installDir() + L"\\StartMenu\\" + name + L".lnk";
    PWSTR p = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &p))) dir = p;
    CoTaskMemFree(p);
    return dir.empty() ? std::wstring() : dir + L"\\" + name + L".lnk";
}

// BitXR was called oxring up to version 0.4.0. Its install (%LOCALAPPDATA%\oxring,
// the oxring OpenXR registration, Apps & features entry and shortcut) is
// removed by install and uninstall.
// Sandboxed: <sandbox>\oxring-legacy, or BITXR_UI_LEGACY_DIR.
std::wstring legacyDir() {
    std::wstring s = env(L"BITXR_UI_LEGACY_DIR");
    if (!s.empty()) return s;
    if (sandboxed()) return installDir() + L"\\oxring-legacy";
    return parentDir(dataDir()) + L"\\oxring";
}
#endif

bool endsWith(std::wstring n, const wchar_t* tail) {
    for (auto& c : n) c = towlower(c);
    const size_t t = wcslen(tail);
    return n.size() >= t && n.compare(n.size() - t, t, tail) == 0;
}
bool isLegacyManifest(const std::wstring& n) { return endsWith(n, L"oxring.json"); }

std::wstring selfPath() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::wstring(buf, n);
}

bool samePath(const std::wstring& a, const std::wstring& b) {
    wchar_t fa[MAX_PATH], fb[MAX_PATH];
    if (!GetFullPathNameW(a.c_str(), MAX_PATH, fa, nullptr) || !GetFullPathNameW(b.c_str(), MAX_PATH, fb, nullptr))
        return false;
    return _wcsicmp(fa, fb) == 0;
}

// A BitXR manifest, or an oxring one (the old name).
bool endsWithManifest(const std::wstring& n) { return endsWith(n, L"bitxr.json") || isLegacyManifest(n); }

#ifndef BITXR_MSI
// An embedded file (RCDATA), or an empty string if this build has none.
std::string payload(int id) {
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10) /* RT_RCDATA */);
    if (!r) return {};
    HGLOBAL g = LoadResource(nullptr, r);
    const void* p = g ? LockResource(g) : nullptr;
    return p ? std::string((const char*)p, SizeofResource(nullptr, r)) : std::string();
}

bool readFile(const std::wstring& path, std::string& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart < (1ll << 30);
    if (ok) {
        out.resize((size_t)size.QuadPart);
        DWORD got = 0;
        ok = out.empty() || (ReadFile(f, out.data(), (DWORD)out.size(), &got, nullptr) && got == out.size());
    }
    CloseHandle(f);
    return ok;
}

bool writeFile(const std::wstring& path, const std::string& data) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = data.empty() || (WriteFile(f, data.data(), (DWORD)data.size(), &put, nullptr) && put == data.size());
    ok = FlushFileBuffers(f) && ok;
    CloseHandle(f);
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

// Moves a file that may be in use (a loaded DLL, a running exe) out of the
// way: Windows lets you rename those, though not delete or overwrite them.
// The leftovers are deleted by the next install or uninstall.
bool moveAside(const std::wstring& path) {
    wchar_t aside[MAX_PATH];
    swprintf(aside, MAX_PATH, L"%s.%llu.old", path.c_str(), (unsigned long long)GetTickCount64());
    return MoveFileExW(path.c_str(), aside, MOVEFILE_REPLACE_EXISTING) != 0;
}

// Writes path.new, then swaps it in.
bool replaceFile(const std::wstring& path, const std::string& data) {
    const std::wstring tmp = path + L".new";
    if (!writeFile(tmp, data)) return false;
    if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    if (moveAside(path) && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH)) return true;
    DeleteFileW(tmp.c_str());
    return false;
}

bool removeFile(const std::wstring& path) {
    if (DeleteFileW(path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND)
        return true;
    return moveAside(path);
}

// Deletes the *.old files moveAside left in dir (those still in use stay).
void deleteLeftovers(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.old").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
    while (FindNextFileW(h, &fd));
    FindClose(h);
}
#endif

std::wstring parentDir(const std::wstring& path) {
    size_t s = path.find_last_of(L"\\/");
    return s == std::wstring::npos ? std::wstring(L".") : path.substr(0, s);
}

#ifndef BITXR_MSI
bool makeDirs(const std::wstring& dir) {
    wchar_t full[MAX_PATH];
    if (!GetFullPathNameW(dir.c_str(), MAX_PATH, full, nullptr)) return false;
    int r = SHCreateDirectoryExW(nullptr, full, nullptr);
    return r == ERROR_SUCCESS || r == ERROR_ALREADY_EXISTS || r == ERROR_FILE_EXISTS;
}

// Major * 1e6 + minor * 1e3 + patch, or -1.
long long parseVersion(const std::string& v) {
    int a = 0, b = 0, c = 0;
    if (v.empty() || sscanf_s(v.c_str(), "%d.%d.%d", &a, &b, &c) < 1) return -1;
    return a * 1000000ll + b * 1000ll + c;
}
#endif

// FileVersion of a DLL as "a.b.c", or empty.
std::string fileVersion(const std::wstring& path) {
    DWORD h = 0, n = GetFileVersionInfoSizeW(path.c_str(), &h);
    if (!n) return {};
    std::vector<char> buf(n);
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!GetFileVersionInfoW(path.c_str(), 0, n, buf.data()) || !VerQueryValueW(buf.data(), L"\\", (void**)&fi, &len) ||
        !fi)
        return {};
    char v[48];
    snprintf(v, sizeof(v), "%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
             HIWORD(fi->dwFileVersionLS));
    return v;
}

#ifndef BITXR_MSI
std::wstring widen(const char* s) {
    std::wstring w;
    while (*s) w += (wchar_t)*s++;
    return w;
}

bool createShortcut(const std::wstring& link, const std::wstring& target) {
    if (link.empty() || !makeDirs(parentDir(link))) return false;
    ComPtr<IShellLinkW> sl;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) return false;
    sl->SetPath(target.c_str());
    sl->SetWorkingDirectory(parentDir(target).c_str());
    sl->SetDescription(L"BitXR settings: foveated rendering for DCS in VR");
    ComPtr<IPersistFile> pf;
    return SUCCEEDED(sl.As(&pf)) && SUCCEEDED(pf->Save(link.c_str(), TRUE));
}

bool writeUninstallEntry(DWORD sizeKb) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, uninstallKey().c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) !=
        ERROR_SUCCESS)
        return false;
    const std::wstring exe = installedExe();
    auto str = [&](const wchar_t* name, const std::wstring& v) {
        return RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(), DWORD((v.size() + 1) * sizeof(wchar_t))) ==
               ERROR_SUCCESS;
    };
    auto dword = [&](const wchar_t* name, DWORD v) {
        return RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&v, sizeof(v)) == ERROR_SUCCESS;
    };
    bool ok = str(L"DisplayName", L"BitXR") && str(L"DisplayVersion", widen(BITXR_VERSION)) &&
              str(L"DisplayIcon", exe) && str(L"InstallLocation", installDir()) &&
              str(L"UninstallString", L"\"" + exe + L"\" --uninstall") && dword(L"NoModify", 1) &&
              dword(L"NoRepair", 1) && dword(L"EstimatedSize", sizeKb);
    RegCloseKey(k);
    return ok;
}

// Deletes every BitXR (and old oxring) manifest value in the OpenXR key except keep.
bool removeLayerValues(const std::wstring& keep) {
    HKEY k;
    LONG r = RegOpenKeyExW(HKEY_CURRENT_USER, regKeyPath().c_str(), 0, KEY_READ | KEY_SET_VALUE, &k);
    if (r == ERROR_FILE_NOT_FOUND) return true;
    if (r != ERROR_SUCCESS) return false;
    std::vector<std::wstring> names;
    for (DWORD i = 0;; i++) {
        wchar_t name[1024];
        DWORD len = 1024;
        if (RegEnumValueW(k, i, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        if (endsWithManifest(name) && _wcsicmp(name, keep.c_str()) != 0) names.push_back(name);
    }
    bool ok = true;
    for (auto& n : names) ok = RegDeleteValueW(k, n.c_str()) == ERROR_SUCCESS && ok;
    RegCloseKey(k);
    return ok;
}

// Removes what an oxring install left (its OpenXR registration goes with
// removeLayerValues): the layer files, the app, the shortcut and the Apps &
// features entry. Keeps oxring.ini and the log. Files in use (a running old
// app) are moved aside and go with the next cleanup.
void removeLegacy() {
    RegDeleteKeyW(HKEY_CURRENT_USER, uninstallKey(L"oxring").c_str());
    const std::wstring link = startMenuLink(L"oxring");
    if (!link.empty()) DeleteFileW(link.c_str());
    const std::wstring dir = legacyDir(), layer = dir + L"\\layer";
    if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    removeFile(layer + L"\\oxring.dll");
    removeFile(layer + L"\\oxring.json");
    deleteLeftovers(layer);
    RemoveDirectoryW(layer.c_str());
    removeFile(dir + L"\\oxring_ui.exe");
    deleteLeftovers(dir);
}
#endif

}  // namespace

std::wstring installDir() {
    std::wstring s = env(L"BITXR_UI_SANDBOX");
    return s.empty() ? dataDir() : s;
}

bool msiInstalled() {
    // "app", not just the key: uninstalling the MSI keeps bitxr.ini, and with it
    // the key and its "ini" value.
    const std::wstring key = sandboxed() ? L"Software\\bitxr-ui-test\\msi" : L"Software\\BitXR";
    for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER})
        if (!(sandboxed() && root == HKEY_LOCAL_MACHINE) &&
            RegGetValueW(root, key.c_str(), L"app", RRF_RT_REG_DWORD, nullptr, nullptr, nullptr) == ERROR_SUCCESS)
            return true;
    return false;
}

std::wstring regKeyPath() {
    std::wstring k = env(L"BITXR_UI_REGKEY");
    return k.empty() ? L"Software\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit" : k;
}

// The OpenXR implicit layers key: the whole PC's, or the user's.
static LONG openLayersKey(bool pc, REGSAM access, HKEY* k) {
    const bool test = !env(L"BITXR_UI_REGKEY").empty();
    return RegOpenKeyExW(pc && !test ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER,
                         (regKeyPath() + (pc && test ? L"-pc" : L"")).c_str(), 0, access, k);
}

static LayerReg readLayerReg(bool pc) {
    LayerReg r;
    r.pc = pc;
    HKEY k;
    if (openLayersKey(pc, KEY_READ, &k) != ERROR_SUCCESS) return r;
    for (DWORD i = 0;; i++) {
        wchar_t name[1024];
        DWORD nameLen = 1024, type = 0, data = 0, dataLen = sizeof(data);
        if (RegEnumValueW(k, i, name, &nameLen, nullptr, &type, (BYTE*)&data, &dataLen) != ERROR_SUCCESS) break;
        if (type == REG_DWORD && endsWithManifest(name)) {
            const bool legacy = isLegacyManifest(name);
            if (r.found && legacy) continue;  // a BitXR registration wins over a leftover oxring one
            r.found = true;
            r.enabled = data == 0;  // OpenXR: 0 = enabled
            r.valueName = name;
            if (!legacy) break;
        }
    }
    RegCloseKey(k);
    return r;
}

LayerReg readLayerReg() {
    const LayerReg r = readLayerReg(true);
    return r.found ? r : readLayerReg(false);
}

static bool writeLayerValue(const LayerReg& r, bool on) {
    HKEY k;
    if (openLayersKey(r.pc, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return false;
    DWORD v = on ? 0 : 1;
    bool ok = RegSetValueExW(k, r.valueName.c_str(), 0, REG_DWORD, (const BYTE*)&v, sizeof(v)) == ERROR_SUCCESS;
    RegCloseKey(k);
    return ok;
}

int setPcLayer(bool on) {
    const LayerReg r = readLayerReg(true);
    return r.found && writeLayerValue(r, on) ? 0 : 1;
}

bool setLayerEnabled(const LayerReg& r, bool on) {
    if (writeLayerValue(r, on)) return true;
    if (!r.pc) return false;
    const std::wstring self = selfPath();
    SHELLEXECUTEINFOW ei{sizeof(ei)};
    ei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    ei.hwnd = GetActiveWindow();
    ei.lpVerb = L"runas";
    ei.lpFile = self.c_str();
    ei.lpParameters = on ? L"--set-layer 1" : L"--set-layer 0";
    ei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&ei) || !ei.hProcess) return false;  // or the user said no
    WaitForSingleObject(ei.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(ei.hProcess, &code);
    CloseHandle(ei.hProcess);
    return code == 0;
}

bool dcsRunning() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{sizeof(pe)};
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (_wcsicmp(pe.szExeFile, L"DCS.exe") == 0) {
            found = true;
            break;
        }
    CloseHandle(snap);
    return found;
}

std::string runningGame(const Config& cfg, unsigned& features) {
    features = 0;
    if (dcsRunning()) {
        features = gameFeatures(cfg, "DCS.exe", "");
        return "DCS";
    }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return {};
    PROCESSENTRY32W pe{sizeof(pe)};
    std::string shown;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && shown.empty(); ok = Process32NextW(snap, &pe)) {
        std::string exe;
        for (const wchar_t* c = pe.szExeFile; *c; c++) exe += *c < 128 ? (char)*c : '?';
        std::string low = exe;
        for (char& c : low) c = (char)tolower((unsigned char)c);
        for (const Game& game : cfg.games) {
            // Only DCS.exe itself is DCS, and * says nothing about which program is a game.
            if (game.name == "*" || game.name.find("dcs") != std::string::npos || low.find(game.name) == std::string::npos) continue;
            features = gameFeatures(cfg, exe, "");
            shown = exe.substr(0, std::min(low.find(".exe"), low.find("-win64")));
            std::replace(shown.begin(), shown.end(), '_', ' ');
            break;
        }
    }
    CloseHandle(snap);
    return shown;
}

void updateSettings(const LayerReg& r) {
    if (!r.found) return;
    const std::vector<std::string> lines = updateIni(parentDir(r.valueName));
    if (lines.empty()) return;
    // The layer starts a new log with DCS. Until then, these lines are at the end of the last one.
    wchar_t over[MAX_PATH];
    const std::wstring path =
        GetEnvironmentVariableW(L"BITXR_LOG", over, MAX_PATH) > 0 ? std::wstring(over) : dataDir() + L"\\bitxr.log";
    FILE* f = _wfsopen(path.c_str(), L"a", _SH_DENYWR);
    if (!f) return;  // DCS is writing it
    SYSTEMTIME t;
    GetLocalTime(&t);
    for (const std::string& l : lines)
        fprintf(f, "%02d:%02d:%02d.%03d %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, l.c_str());
    fclose(f);
}

InstallState checkInstall(const LayerReg& r) {
    InstallState s;
#ifndef BITXR_MSI
    const std::string dll = payload(kPayloadDll), json = payload(kPayloadManifest);
    s.canInstall = !dll.empty() && !json.empty();
#endif
    s.installed = r.found;
    s.runningInstalled = samePath(selfPath(), installedExe());
    s.msi = msiInstalled() || r.pc;
    if (!s.installed) return s;
    // The installed layer is the DLL next to the registered manifest.
    s.legacy = isLegacyManifest(r.valueName);
    const std::wstring dllPath = parentDir(r.valueName) + (s.legacy ? L"\\oxring.dll" : L"\\bitxr.dll");
    s.installedVersion = fileVersion(dllPath);
#ifndef BITXR_MSI
    if (!s.canInstall || s.msi) return s;
    long long theirs = parseVersion(s.installedVersion), ours = parseVersion(BITXR_VERSION);
    if (s.legacy) {  // always replaced by BitXR, whatever its version
        s.updateAvailable = true;
        s.newer = true;
        return s;
    }
    if (theirs > ours) return s;  // never offer to go back to an older version
    std::string have;
    s.updateAvailable = !samePath(r.valueName, layerDir() + L"\\bitxr.json") ||  // registered from elsewhere
                        !readFile(dllPath, have) || have != dll || !readFile(r.valueName, have) || have != json ||
                        !readFile(parentDir(r.valueName) + L"\\bitxr.ini.example", have) || have != payload(kPayloadIni);
    s.newer = s.updateAvailable && theirs >= 0 && theirs < ours;
    HKEY k;
    bool entry = RegOpenKeyExW(HKEY_CURRENT_USER, uninstallKey().c_str(), 0, KEY_READ, &k) == ERROR_SUCCESS;
    if (entry) RegCloseKey(k);
    s.incomplete = !entry || GetFileAttributesW(installedExe().c_str()) == INVALID_FILE_ATTRIBUTES;
#endif
    return s;
}

#ifndef BITXR_MSI
std::string installLayer() {
    if (msiInstalled() || readLayerReg().pc)
        return "BitXR was installed with the BitXR MSI installer. Uninstall it in Windows Settings, Apps, first.";
    if (dcsRunning()) return "Close DCS first. It keeps the layer loaded while it runs.";
    const std::string dll = payload(kPayloadDll), json = payload(kPayloadManifest), ini = payload(kPayloadIni);
    if (dll.empty() || json.empty() || ini.empty()) return "This build of the app doesn't include the layer.";
    const LayerReg before = readLayerReg();
    const bool enable = !before.found || before.enabled;

    const std::wstring dir = layerDir(), manifest = dir + L"\\bitxr.json";
    if (!makeDirs(dir)) return "Couldn't create the BitXR folder.";
    deleteLeftovers(dir);
    deleteLeftovers(installDir());
    if (!replaceFile(dir + L"\\bitxr.dll", dll) || !replaceFile(manifest, json) ||
        !replaceFile(dir + L"\\bitxr.ini.example", ini))
        return "Couldn't write the layer files. Close any VR apps and try again.";

    // This app, so the Start menu and Apps & features have one to start.
    std::string self;
    if (!samePath(selfPath(), installedExe()) &&
        !(readFile(selfPath(), self) && replaceFile(installedExe(), self)))
        return "Couldn't copy the settings app to the BitXR folder.";

    // Register the layer; drop registrations of other copies (install.ps1, builds).
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, regKeyPath().c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) !=
        ERROR_SUCCESS)
        return "Couldn't register the layer with OpenXR.";
    DWORD v = enable ? 0 : 1;
    bool ok = RegSetValueExW(k, manifest.c_str(), 0, REG_DWORD, (const BYTE*)&v, sizeof(v)) == ERROR_SUCCESS;
    RegCloseKey(k);
    if (!ok) return "Couldn't register the layer with OpenXR.";
    removeLayerValues(manifest);  // includes an oxring registration
    removeLegacy();

    std::string exe;
    readFile(installedExe(), exe);
    createShortcut(startMenuLink(), installedExe());
    writeUninstallEntry(DWORD((dll.size() + exe.size()) / 1024));
    updateSettings(readLayerReg());
    return {};
}

std::string uninstallLayer(bool* selfDelete) {
    *selfDelete = false;
    if (msiInstalled() || readLayerReg().pc)
        return "BitXR was installed with the BitXR MSI installer. Uninstall it in Windows Settings, Apps.";
    if (dcsRunning()) return "Close DCS first. It keeps the layer loaded while it runs.";
    if (!removeLayerValues(L"")) return "Couldn't remove the layer from the OpenXR registry key.";
    RegDeleteKeyW(HKEY_CURRENT_USER, uninstallKey().c_str());
    removeLegacy();
    const std::wstring link = startMenuLink();
    if (!link.empty()) DeleteFileW(link.c_str());
    if (sandboxed()) RemoveDirectoryW(parentDir(link).c_str());

    const std::wstring dir = layerDir();
    removeFile(dir + L"\\bitxr.dll");
    removeFile(dir + L"\\bitxr.json");
    removeFile(dir + L"\\bitxr.ini.example");
    deleteLeftovers(dir);
    RemoveDirectoryW(dir.c_str());
    deleteLeftovers(installDir());

    const std::wstring exe = installedExe();
    if (samePath(selfPath(), exe))
        *selfDelete = true;  // the running installed copy: deleted after it exits
    else
        removeFile(exe);
    return {};
}

void removeSelf() {
    // A running exe can't be deleted, but it can be renamed: into the user's
    // Temp folder, which Windows cleans up. Elsewhere (another drive), aside
    // in place, where the next install deletes it.
    const std::wstring self = selfPath();
    wchar_t temp[MAX_PATH], to[MAX_PATH];
    const DWORD n = GetTempPathW(MAX_PATH, temp);
    if (n > 0 && n < MAX_PATH) {
        swprintf(to, MAX_PATH, L"%sBitXR.%llu.old", temp, (unsigned long long)GetTickCount64());
        if (MoveFileExW(self.c_str(), to, 0)) return;
    }
    moveAside(self);
}
#endif

}  // namespace bitxr
