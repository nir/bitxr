#pragma once
#include <string>

namespace bitxr {

// The settings app carries the layer (DLL, manifest, example ini) as resources
// and installs it for the whole PC, which Windows asks the user to allow:
//   Program Files\BitXR\layer\bitxr.dll, bitxr.json     the layer
//   Program Files\BitXR\BitXR.exe                       this app
//   HKLM OpenXR implicit layer value, Start menu shortcut, Apps & features entry.
// Not per user (as up to 0.6.8): the OpenXR loader ignores HKCU layers in a
// program that runs as administrator. The settings and the log stay the user's,
// in %LOCALAPPDATA%\BitXR.
// The app itself runs without admin rights. For the PC's part it starts itself
// as administrator (--machine-install, --machine-uninstall), then does the
// user's part: bitxr.ini, and removing an earlier per-user install.
// The MSI variant (BITXR_MSI builds) installs the same files with the BitXR MSI
// instead, which marks its install with HKLM\Software\BitXR; then the app
// neither installs nor uninstalls (see InstallState::msi), and the code for it
// isn't in that build.
// For tests, BITXR_UI_SANDBOX=<dir> moves the files (the PC's to <dir>\pc), the
// shortcuts and the Apps & features entries (to HKCU\Software\bitxr-ui-test),
// and BITXR_UI_REGKEY=<key under HKCU> the OpenXR key (the PC's to <key>-pc).
// Nothing asks for admin rights then.

struct LayerReg {
    bool found = false;
    bool enabled = false;    // DCS uses it: not turned off in the registry, nor with the app's switch
    bool regOff = false;     // turned off in the registry, by another program
    bool perUser = false;    // an earlier BitXR's registration, in HKCU
    std::wstring valueName;  // the manifest path
};

LayerReg readLayerReg();
// The switch is a setting ([bitxr] layer), so it needs no admin rights.
void setLayerEnabled(bool on);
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

// The BitXR MSI is installed (HKLM\Software\BitXR has its "app" value; HKCU: an MSI up to 0.6.8).
bool msiInstalled();
InstallState checkInstall(const LayerReg& r);

#ifndef BITXR_MSI
// Install or update, both parts. Keeps the settings and the layer's switch.
// Returns an empty string on success, else what went wrong.
std::string installLayer();

// Removes everything installLayer added except the settings and the log. When
// this process is the installed copy, its exe is moved away (selfMoved = true):
// the app should close.
std::string uninstallLayer(bool* selfMoved);

// The PC's part, in the process started as administrator: an exit code.
int machineInstall();
int machineUninstall();
#endif

}  // namespace bitxr
