#pragma once
#include <string>

namespace oxring {

// The settings app carries the layer (DLL, manifest, example ini) as resources
// and installs it per user, without admin rights:
//   %LOCALAPPDATA%\oxring\layer\oxring.dll, oxring.json   the layer
//   %LOCALAPPDATA%\oxring\oxring_ui.exe                    this app
//   HKCU OpenXR implicit layer value, Start menu shortcut, Apps & features entry.
// For tests, OXRING_UI_SANDBOX=<dir> moves the files, the shortcut and the
// Apps & features entry (to HKCU\Software\oxring-ui-test\Uninstall), and
// OXRING_UI_REGKEY moves the OpenXR key.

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
    std::string installedVersion;  // of the installed DLL, e.g. "0.3.0"; empty if it has no version
    bool canInstall = false;       // this app carries the layer
    bool runningInstalled = false; // this process is the installed copy of the app
};
InstallState checkInstall(const LayerReg& r);

// Install or update: files, registry, shortcut, Apps & features. Keeps the
// layer's enabled state on update; a new install is enabled. Returns an empty
// string on success, else what went wrong.
std::string installLayer();

// Removes everything installLayer added except oxring.ini and the log. When this
// process is the installed copy, it is deleted once the app exits (selfDelete).
std::string uninstallLayer(bool* selfDelete);

std::wstring installDir();

}  // namespace oxring
