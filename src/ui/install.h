#pragma once
#include <string>

#include "../config.h"

namespace bitxr {

// The settings app carries the layer (DLL, manifest, example ini) as resources
// and installs it per user, without admin rights:
//   %LOCALAPPDATA%\BitXR\layer\bitxr.dll, bitxr.json   the layer
//   %LOCALAPPDATA%\BitXR\layer\bitxr.ini.example       every setting, explained
//   %LOCALAPPDATA%\BitXR\BitXR.exe                       this app
//   HKCU OpenXR implicit layer value, Start menu shortcut, Apps & features entry.
// The MSI variant (BITXR_MSI builds) installs the same files with the BitXR MSI
// instead, for the whole PC: in Program Files, with the layer's value in HKLM. It
// marks its install with HKLM\Software\BitXR; then the app neither installs nor
// uninstalls (see InstallState::msi), and the code for it isn't in that build.
// For tests, BITXR_UI_SANDBOX=<dir> moves the files, the shortcut and the
// Apps & features entry (to HKCU\Software\bitxr-ui-test\Uninstall), and
// BITXR_UI_REGKEY moves the OpenXR key (the PC's to <key>-pc, under HKCU too).

struct LayerReg {
    bool found = false;
    bool enabled = false;
    bool pc = false;         // registered for the whole PC (HKLM), by the MSI
    std::wstring valueName;  // the manifest path
};

std::wstring regKeyPath();
LayerReg readLayerReg();
// Brings the user's bitxr.ini up to date with the installed layer's example
// (ini_merge.h), and adds what it did to the log. Nothing if no layer is installed.
void updateSettings(const LayerReg& r);
// Turns the layer's registry value on or off. In HKLM that takes admin rights:
// the app starts itself as administrator for it (--set-layer 0|1), after Windows
// asked the user.
bool setLayerEnabled(const LayerReg& r, bool on);
int setPcLayer(bool on);  // in that process: an exit code
bool dcsRunning();
// The game of [games] that runs now, by its exe: its name to show ("DCS", "Kayak VR") and its features.
// Empty when none does.
std::string runningGame(const Config& cfg, unsigned& features);

struct InstallState {
    bool installed = false;        // the OpenXR layer is registered
    bool updateAvailable = false;  // this app carries a different layer than the installed one, not an older version
    bool newer = false;            // ... and a newer version (else the same version, another build)
    bool incomplete = false;       // installed without the app copy or Apps & features entry (install.ps1)
    bool legacy = false;           // the installed layer is the old oxring (BitXR up to 0.4.0)
    std::string installedVersion;  // of the installed DLL, e.g. "0.3.0"; empty if it has no version
    bool canInstall = false;       // this app carries the layer
    bool runningInstalled = false; // this process is the installed copy of the app
    bool msi = false;              // installed by the BitXR MSI, or for the whole PC: the app doesn't install, update or uninstall
};

// The BitXR MSI is installed (HKLM\Software\BitXR has its "app" value; HKCU: an MSI up to 0.6.8).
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
