// The MSI's one custom action. BitXR's MSIs up to 0.6.8 installed per user, and
// Windows Installer doesn't upgrade from per user to per machine, so this MSI
// uninstalls such a BitXR itself: with Windows' own msiexec, after Install is
// clicked and before this install starts (two can't run at once). Runs as the
// user, without admin rights. bitxr.ini and the other settings stay.
#include <windows.h>
#include <msi.h>
#include <msiquery.h>

#include <string>
#include <vector>

extern "C" UINT __stdcall RemovePerUserBitXR(MSIHANDLE h) {
    wchar_t upgrade[64];
    DWORD n = 64;
    if (MsiGetPropertyW(h, L"UpgradeCode", upgrade, &n) != ERROR_SUCCESS) return ERROR_INSTALL_FAILURE;

    std::vector<std::wstring> codes;
    wchar_t code[39];
    for (DWORD i = 0; MsiEnumRelatedProductsW(upgrade, 0, i, code) == ERROR_SUCCESS; i++) {
        // Installed by this user, for this user only?
        DWORD len = 0;
        const UINT r = MsiGetProductInfoExW(code, nullptr, MSIINSTALLCONTEXT_USERUNMANAGED,
                                            INSTALLPROPERTY_VERSIONSTRING, nullptr, &len);
        if (r == ERROR_SUCCESS || r == ERROR_MORE_DATA) codes.push_back(code);
    }

    wchar_t sys[MAX_PATH];
    if (!GetSystemDirectoryW(sys, MAX_PATH)) return ERROR_INSTALL_FAILURE;
    const std::wstring exe = std::wstring(sys) + L"\\msiexec.exe";
    for (const auto& c : codes) {
        std::wstring cmd = L"\"" + exe + L"\" /x " + c + L" /qn /norestart";
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        DWORD result = ERROR_INSTALL_FAILURE;
        if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, INFINITE);
            GetExitCodeProcess(pi.hProcess, &result);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        if (result == ERROR_SUCCESS || result == ERROR_SUCCESS_REBOOT_REQUIRED || result == ERROR_UNKNOWN_PRODUCT)
            continue;
        PMSIHANDLE rec = MsiCreateRecord(1);
        MsiRecordSetStringW(rec, 0,
                            L"Couldn't remove the earlier BitXR. Uninstall it in Windows Settings, Apps, Installed "
                            L"apps, then run this installer again. Your settings stay.");
        MsiProcessMessage(h, INSTALLMESSAGE(INSTALLMESSAGE_ERROR | MB_OK | MB_ICONERROR), rec);
        return ERROR_INSTALL_FAILURE;
    }
    return ERROR_SUCCESS;
}
