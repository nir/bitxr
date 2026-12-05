#include "install.h"

#include <windows.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <cstdio>
#include <string>
#include <vector>

#include "config.h"
#include "log.h"
#include "payload.h"

using Microsoft::WRL::ComPtr;

namespace oxring {
namespace {

std::wstring env(const wchar_t* name) {
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(name, buf, MAX_PATH);
    return n > 0 && n < MAX_PATH ? std::wstring(buf) : std::wstring();
}

bool sandboxed() { return !env(L"OXRING_UI_SANDBOX").empty(); }

std::wstring uninstallKey() {
    return sandboxed() ? L"Software\\oxring-ui-test\\Uninstall\\oxring"
                       : L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\oxring";
}

std::wstring layerDir() { return installDir() + L"\\layer"; }
std::wstring installedExe() { return installDir() + L"\\oxring_ui.exe"; }

std::wstring startMenuLink() {
    if (sandboxed()) return installDir() + L"\\StartMenu\\oxring.lnk";
    PWSTR p = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &p))) dir = p;
    CoTaskMemFree(p);
    return dir.empty() ? std::wstring() : dir + L"\\oxring.lnk";
}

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

bool endsWithManifest(std::wstring n) {
    for (auto& c : n) c = towlower(c);
    return n.size() >= 11 && n.compare(n.size() - 11, 11, L"oxring.json") == 0;
}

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

std::wstring parentDir(const std::wstring& path) {
    size_t s = path.find_last_of(L"\\/");
    return s == std::wstring::npos ? std::wstring(L".") : path.substr(0, s);
}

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
    sl->SetDescription(L"oxring settings: foveated rendering for DCS in VR");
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
    bool ok = str(L"DisplayName", L"oxring") && str(L"DisplayVersion", widen(OXRING_VERSION)) &&
              str(L"DisplayIcon", exe) && str(L"InstallLocation", installDir()) &&
              str(L"UninstallString", L"\"" + exe + L"\" --uninstall") && dword(L"NoModify", 1) &&
              dword(L"NoRepair", 1) && dword(L"EstimatedSize", sizeKb);
    RegCloseKey(k);
    return ok;
}

// Deletes every oxring manifest value in the OpenXR key except keep.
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

}  // namespace

std::wstring installDir() {
    std::wstring s = env(L"OXRING_UI_SANDBOX");
    return s.empty() ? dataDir() : s;
}

std::wstring regKeyPath() {
    std::wstring k = env(L"OXRING_UI_REGKEY");
    return k.empty() ? L"Software\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit" : k;
}

LayerReg readLayerReg() {
    LayerReg r;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, regKeyPath().c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) return r;
    for (DWORD i = 0;; i++) {
        wchar_t name[1024];
        DWORD nameLen = 1024, type = 0, data = 0, dataLen = sizeof(data);
        if (RegEnumValueW(k, i, name, &nameLen, nullptr, &type, (BYTE*)&data, &dataLen) != ERROR_SUCCESS) break;
        if (type == REG_DWORD && endsWithManifest(name)) {
            r.found = true;
            r.enabled = data == 0;  // OpenXR: 0 = enabled
            r.valueName = name;
            break;
        }
    }
    RegCloseKey(k);
    return r;
}

bool setLayerEnabled(const LayerReg& r, bool on) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, regKeyPath().c_str(), 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return false;
    DWORD v = on ? 0 : 1;
    bool ok = RegSetValueExW(k, r.valueName.c_str(), 0, REG_DWORD, (const BYTE*)&v, sizeof(v)) == ERROR_SUCCESS;
    RegCloseKey(k);
    return ok;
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

InstallState checkInstall(const LayerReg& r) {
    InstallState s;
    const std::string dll = payload(kPayloadDll), json = payload(kPayloadManifest);
    s.canInstall = !dll.empty() && !json.empty();
    s.installed = r.found;
    s.runningInstalled = samePath(selfPath(), installedExe());
    if (!s.installed || !s.canInstall) return s;
    // The installed layer is the DLL next to the registered manifest.
    const std::wstring dllPath = parentDir(r.valueName) + L"\\oxring.dll";
    s.installedVersion = fileVersion(dllPath);
    long long theirs = parseVersion(s.installedVersion), ours = parseVersion(OXRING_VERSION);
    if (theirs > ours) return s;  // never offer to go back to an older version
    std::string have;
    s.updateAvailable = !samePath(r.valueName, layerDir() + L"\\oxring.json") ||  // registered from elsewhere
                        !readFile(dllPath, have) || have != dll || !readFile(r.valueName, have) || have != json;
    s.newer = s.updateAvailable && theirs >= 0 && theirs < ours;
    HKEY k;
    bool entry = RegOpenKeyExW(HKEY_CURRENT_USER, uninstallKey().c_str(), 0, KEY_READ, &k) == ERROR_SUCCESS;
    if (entry) RegCloseKey(k);
    s.incomplete = !entry || GetFileAttributesW(installedExe().c_str()) == INVALID_FILE_ATTRIBUTES;
    return s;
}

std::string installLayer() {
    if (dcsRunning()) return "Close DCS first. It keeps the layer loaded while it runs.";
    const std::string dll = payload(kPayloadDll), json = payload(kPayloadManifest), ini = payload(kPayloadIni);
    if (dll.empty() || json.empty()) return "This build of the app doesn't include the layer.";
    const LayerReg before = readLayerReg();
    const bool enable = !before.found || before.enabled;

    const std::wstring dir = layerDir(), manifest = dir + L"\\oxring.json";
    if (!makeDirs(dir)) return "Couldn't create the oxring folder.";
    deleteLeftovers(dir);
    deleteLeftovers(installDir());
    if (!replaceFile(dir + L"\\oxring.dll", dll) || !replaceFile(manifest, json))
        return "Couldn't write the layer files. Close any VR apps and try again.";

    // The settings file, only if there is none yet.
    const std::wstring iniPath = configPath();
    if (!ini.empty() && GetFileAttributesW(iniPath.c_str()) == INVALID_FILE_ATTRIBUTES && makeDirs(parentDir(iniPath)))
        writeFile(iniPath, ini);

    // This app, so the Start menu and Apps & features have one to start.
    std::string self;
    if (!samePath(selfPath(), installedExe()) &&
        !(readFile(selfPath(), self) && replaceFile(installedExe(), self)))
        return "Couldn't copy the settings app to the oxring folder.";

    // Register the layer; drop registrations of other copies (install.ps1, builds).
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, regKeyPath().c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) !=
        ERROR_SUCCESS)
        return "Couldn't register the layer with OpenXR.";
    DWORD v = enable ? 0 : 1;
    bool ok = RegSetValueExW(k, manifest.c_str(), 0, REG_DWORD, (const BYTE*)&v, sizeof(v)) == ERROR_SUCCESS;
    RegCloseKey(k);
    if (!ok) return "Couldn't register the layer with OpenXR.";
    removeLayerValues(manifest);

    std::string exe;
    readFile(installedExe(), exe);
    createShortcut(startMenuLink(), installedExe());
    writeUninstallEntry(DWORD((dll.size() + exe.size()) / 1024));
    return {};
}

std::string uninstallLayer(bool* selfDelete) {
    *selfDelete = false;
    if (dcsRunning()) return "Close DCS first. It keeps the layer loaded while it runs.";
    if (!removeLayerValues(L"")) return "Couldn't remove the layer from the OpenXR registry key.";
    RegDeleteKeyW(HKEY_CURRENT_USER, uninstallKey().c_str());
    const std::wstring link = startMenuLink();
    if (!link.empty()) DeleteFileW(link.c_str());
    if (sandboxed()) RemoveDirectoryW(parentDir(link).c_str());

    const std::wstring dir = layerDir();
    removeFile(dir + L"\\oxring.dll");
    removeFile(dir + L"\\oxring.json");
    deleteLeftovers(dir);
    RemoveDirectoryW(dir.c_str());
    deleteLeftovers(installDir());

    const std::wstring exe = installedExe();
    if (samePath(selfPath(), exe)) {
        // A running exe can't delete itself: a hidden cmd waits ~3 s for the
        // app to exit, then deletes it.
        std::wstring cmd = L"cmd.exe /d /c ping -n 4 127.0.0.1 >nul & del /f /q \"" + exe + L"\"";
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr,
                           nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        *selfDelete = true;
    } else {
        removeFile(exe);
    }
    return {};
}

}  // namespace oxring
