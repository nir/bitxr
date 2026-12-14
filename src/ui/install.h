#pragma once
#include <string>

namespace bitxr {

// The settings app carries the layer (DLL, manifest, example ini) as resources
// and installs it per user, without admin rights:
//   %LOCALAPPDATA%\BitXR\layer\bitxr.dll, bitxr.json   the layer
//   %LOCALAPPDATA%\BitXR\BitXR.exe                       this app
//   HKCU OpenXR implicit layer value, Start menu shortcut, Apps & features entry.
// The MSI variant (BITXR_MSI builds) installs the same files with the BitXR MSI
// instead, which marks its install with HKCU\Software\BitXR; then the app
// neither installs nor uninstalls (see InstallState::msi), and the code for it
// isn't in that build.
// For tests, BITXR_UI_SANDBOX=<dir> moves the files, the shortcut and the
// Apps & features entry (to HKCU\Software\bitxr-ui-test\Uninstall), and
// BITXR_UI_REGKEY moves the OpenXR key.

struct LayerReg {
    bool found = false;
    bool enabled = false;
    std::wstring valueName;  // the manifest path
};

std::wstring regKeyPath();
LayerReg readLayerReg();
bool setLayerEnabled(const LayerReg& r, bool on);
bool dcsRunning();

struct InstallState {
    bool installed = false;        // the OpenXR layer is registered
    bool updateAvailable = false;  // this app carries a different layer than the installed one, not an older version
    bool newer = false;            // ... and a newer version (else the same version, another build)
    bool incomplete = false;       // installed without the app copy or Apps & features entry (install.ps1)
    bool legacy = false;           // the installed layer is the old oxring (BitXR up to 0.4.0)
    std::string installedVersion;  // of the installed DLL, e.g. "0.3.0"; empty if it has no version
    bool canInstall = false;       // this app carries the layer
    bool runningInstalled = false; // this process is the installed copy of the app
    bool msi = false;              // installed by the BitXR MSI: the installer updates and uninstalls, not the app
};

// The BitXR MSI is installed (HKCU\Software\BitXR has its "app" value).
bool msiInstalled();
InstallState checkInstall(const LayerReg& r);

#ifndef BITXR_MSI
// Install or update: files, registry, shortcut, Apps & features. Keeps the
// layer's enabled state on update; a new install is enabled. Returns an empty
// string on success, else what went wrong.
std::string installLayer();

// Removes everything installLayer added except bitxr.ini and the log. When this
// process is the installed copy, its exe is left (selfDelete = true): call
// removeSelf as the app exits, if BitXR is still uninstalled then.
std::string uninstallLayer(bool* selfDelete);

// Takes this running exe out of the install folder: moved into the user's
// Temp folder (Windows cleans it up), or else renamed aside in place.
void removeSelf();
#endif

std::wstring installDir();

}  // namespace bitxr
