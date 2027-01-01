# BitXR: technical notes

For developers and the curious. Pilots: see the [README](../README.md).

BitXR is an OpenXR API layer for Windows that adds foveated variable rate
shading to DCS World (D3D11) on NVIDIA GPUs, via NVAPI: to the main 3D passes
(the scene), and with a coarser mask to DCS's screen space ambient occlusion
(SSAO) and water passes. It never changes the
resolution: the size DCS is told, the swapchains, the views and the pixels DCS
renders all reach the runtime as DCS made them. With `downsample=1`, eyes that
DCS renders larger than `downsample_scale` x the recommended size are shrunk to
that size with an area-correct filter. (The earlier upscaling version is tagged
`upscale-v0.3`.)

## Contents

- [How it works](#how-it-works)
  - [The VRS hook](#the-vrs-hook)
  - [Effects: SSAO and water](#effects-ssao-and-water)
  - [Eye tracking](#eye-tracking)
- [Building](#building)
- [Testing without a headset](#testing-without-a-headset)
- [Installing](#installing)
- [Settings app](#settings-app)
- [Settings](#settings)
- [Log](#log)
  - [Per-pass GPU timing (`vrs_trace=3`)](#per-pass-gpu-timing-vrs_trace3)
- [Notes for DCS](#notes-for-dcs)
- [Status](#status)

## How it works

| OpenXR call | What BitXR does |
| --- | --- |
| `xrCreateSession` | Takes the app's D3D11 device, initialises NVAPI and checks for VRS support, and installs the render-target hooks. Non-D3D11 sessions pass through. |
| `xrCreateSwapchain` | Passes the request through unchanged and remembers the images (to tell the eyes apart, and for what BitXR draws itself). |
| `xrLocateViews` | Takes each eye's FOV to find where the eye's centre falls in its image (VD's FOV is asymmetric). With `[fov]` on, DCS gets the narrower edges set there. |
| `xrReleaseSwapchainImage` | With `vrs_debug=1`, tints the image by shading rate before handing it on; also where `show_border`'s lines, `vrs_cycle`'s digits and the soft edges of `[fov]` are drawn. |
| `xrBeginFrame` / `xrEndFrame` | Whole-frame GPU timing for the stats line; reads the per-eye image size from the projection views; builds the shading-rate images. The frame is passed on unchanged, except that the stats panel and the message after a keyboard shortcut are added as layers of their own, `downsample=1` and the nose strip of `[fov]` hand in pictures of BitXR's own in place of DCS's, and the `[pacing]` modes that let DCS go early hand the frame in with the runtime's display time. |
| `xrCreateInstance` | For an app BitXR works on, adds `XR_EXT_eye_gaze_interaction` to the app's extensions, unless eye tracking is off, and creates the instance as asked if the runtime refuses (see [Eye tracking](#eye-tracking)). |
| `xrAttachSessionActionSets` / `xrSyncActions` | With eye tracking: BitXR's own action set (one pose action bound to the eye gaze) goes along with the app's. Only when the instance has eye gaze. Controller tilt adds its set the same way, and the two are handed on one after the other. The app's sets and bindings are unchanged. |

### The VRS hook

BitXR hooks `ID3D11DeviceContext::OMSetRenderTargets` and
`OMSetRenderTargetsAndUnorderedAccessViews`: the functions in d3d11.dll, with
MinHook. (Patching the context's vtable doesn't stick: the D3D11 runtime
rewrites those entries itself, for example after `SwapDeviceContextState`.)
When DCS binds a render target whose size is exactly the per-eye image (or a
side-by-side pair) and, by default, a depth buffer, the hook binds a
shading-rate image with `NvAPI_D3D11_RSSetShadingRateResourceView` and enables
it with `NvAPI_D3D11_RSSetViewportsPixelShadingRates`. The SSAO and water
passes get their own mask (see Effects below). Any other render target
(shadow maps, UI, most post-processing) turns it off again.

The shading-rate image has one byte per 16x16 tile, in three rings
(`inner_deg`, `outer_deg`, `edge_deg` in `[mask.binocular]`, degrees from the
ring centre):

| Ring | Default rate |
| --- | --- |
| inside `inner_deg` (20°) | 1x1 |
| up to `outer_deg` (29°) | 2x1 (half horizontal, full vertical resolution) |
| up to `edge_deg` (40°) | 2x2 |
| beyond `edge_deg` | 4x4 (`edge_deg=90`: none) |

The rings are defined by viewing direction (the tangent of the angle from
straight ahead, from each eye's FOV), the same for both eyes, and each eye's
full-rate and mid regions are stretched towards the nose by the parallax of an
object at `near` metres: (IPD/2)/near, with the IPD taken from the eye
positions VD reports. A cockpit dial at least that far away then gets the same
rate in both eyes, instead of 1x1 in one eye and 2x2 in the other. Any rate
works in either ring (e.g. `far_rate=4x4` or `2x4` for more savings at the
edges). `radial` coarsens only along the direction away from the centre: 2x1
left/right, 1x2 above/below, 2x2 on the diagonals (4x2/2x4/4x4 in the far
ring). `center_y_deg` puts the ring centre that many degrees above straight
ahead (default -13, below). All of these are angles, independent of the
headset's FOV and the resolution, so cropping the view with VD's FOV tangents
or changing the resolution doesn't move or resize the rings.

Whenever the mask is (re)built, the log gets one line per eye with the share of
the image at each rate, and a colour-coded PNG of the mask
(`mask_binocular_<L|R|pair>_<w>x<h>.png`, one 4x4 block per 16x16
tile, colours as the debug tint, dark grey = 1x1) is written next to the log.

To pick
the right eye the hook needs to know which eye a render target belongs to:

- a side-by-side image: left half left eye, right half right eye;
- a swapchain image: the eye whose projection view uses that swapchain;
- any other eye-size target, by drawing order: DCS draws the whole left eye,
  writes it into the left swapchain image, then draws the right eye. Passes
  before the left swapchain image is bound are the left eye, after it the
  right. This is used only while the previous frame showed that order (left
  image bound, then right image), so it holds with or without MSAA and with
  any number of depth buffers;
- otherwise, by depth buffer (or texture) bind order: the first one bound in a
  frame is taken as the left eye, the second as the right.

The log says which rule is in use ("eyes told apart by drawing order"), and
the `vrs: bind` and `vrs_trace` lines say which rule decided each pass.

### Effects: SSAO and water

`[effects]` applies the same VRS to two of DCS's screen-space passes, which
have no depth buffer and so never match the scene rule above:

- **SSAO:** the AO pass and its blur, R8 targets at half the scene size.
- **Water** (`water_*` keys; "X" in the log): an HDR pass at 2/3 of the eye size,
  one per eye, also with an upscaler. The UI calls it water.

The scene size is the size DCS renders the 3D world at: the eye size, or
smaller with an upscaler such as DLSS. It is read off DCS's geometry pass (five
RG8 targets and a depth buffer, in the eye's shape); the log says "effects: the
3D scene is rendered at ...". Until that pass is seen, the eye size is used.
The scene passes get VRS at that size as they do at the eye size, but no
coarser than 2x2: 4x4 shows artefacts once DLSS has enlarged it.

With `ssao_foveate` / `water_foveate` the hook binds a "soft" mask built for that
pass's size from the same rings, with the effects' own rates (`[effects]`
`mid_rate`, `far_rate`, `edge_rate`): 1x1 inside `inner_deg`, 1x2 out to
`outer_deg`, 2x2 out to `edge_deg`, 4x4 beyond by default (a 2x2 second ring
showed SSAO's noise as moire). With `adaptive=1`, while the GPU load is above
`adaptive_load_high` the mask is coarser (`perf_inner_rate` and so on, by
default 1x2 / 2x2 / 2x4 / 4x4) and SSLR is skipped, and the log
says "effects: performance mode on". If that isn't enough (the load, averaged
over a second after a second of settling, is still above `adaptive_load_high`),
`adaptive_ssao_off=1` skips SSAO too, as `ssao_off` does, until load plus that
saving stays under `adaptive_load_low`; the log says "effects: adaptive SSAO
off". The savings are timed on the passes: for a second the first time the
load nears `adaptive_load_high` (6 points under it), and for a second starting
a second after each switch (each window replacing the last number for its
rate, full or coarse), GPU timestamps go around the
SSAO, SSLR and water passes on the immediate context (read back frames later,
without waiting), and their time at full rate minus at coarse, per second, is
the saving in points of load ("effects: timed at ..."), counted as 3 at
least because the two are timed in different scenes. Stepping back needs
load plus saving under `adaptive_load_low` for `adaptive_quiet_sec`, counted
from a second after the switch, so the decision comes about 2 s after it. These passes ignore `vrs=`: the scene and
the effects are switched separately. `ssao_off` / `water_off` don't use VRS: they
skip the pass and clear its target (white = no occlusion for SSAO, black for
water).

`vrs_debug=1` tints the image sent to VD by rate so the rings can be tuned in
the headset. BitXR writes to DCS's images only for that overlay, for
`show_border`'s lines, for `vrs_cycle`'s digits and for the soft edges of
`[fov]` (`fade_deg`), each when it is switched on, and its own draws never use
VRS. (A skipped pass's own target is cleared, see above.)

Games whose exe name or OpenXR application name isn't in `[games]` see the layer
as a pure passthrough (it doesn't even hook their calls).

### Eye tracking

The foveation rings follow the gaze, if `tracking=1` in `eye-tracking.ini` (off by
default). The code:

| File | What it does |
| --- | --- |
| `eye.cpp` | the gaze from OpenXR: the action set, attach, sync, locate |
| `eye_logic.cpp` | when the rings move, hold or go back; the status in words |
| `eye_layer.cpp` | puts these together for `layer.cpp`'s hooks |
| `eye_mask.cpp`, `vrs_eye.cpp` | the masks around the gaze, and their upload |
| `eye_settings.cpp`, `eye_status.cpp` | the settings; the status for the app |

**Off when the app starts** (`tracking=0`): the instance is created as asked, and
none of what follows happens. Actions can only be attached when a session
starts, so it needs a new start to come on. **Switched off in flight**: the
app's sync passes through unchanged and the gaze isn't located. The same with
geometry, SSAO and water foveation all off (or SSAO and water themselves), since
there are no rings to move; Adaptive leaving SSAO out doesn't count.

Eye gaze in OpenXR is an input action (`XR_EXT_eye_gaze_interaction`), so the
layer needs an action set of its own next to the app's:

1. **Instance.** Created with the extension added; if that fails, as the app
   asked.
2. **Attach.** The app's `xrAttachSessionActionSets` takes along the set
   `bitxr_eye_gaze` with one pose action, bound to
   `/user/eyes_ext/input/gaze_ext/pose`. If the runtime refuses it, the app's own
   call is made and eye tracking is off for the session. If it refuses the app's
   own call too, the app gets that error, and its next attach takes the set along
   again.
3. **Sync.** The app's `xrSyncActions` takes the set along. Refused with it but
   not without it: off for the session. Refused both ways three times in a
   row: only the app's own calls are made until one works again.
4. **Never on the app's behalf.** A session's action sets can be attached once,
   so if the layer attached by itself, the app's own attach would fail. If the
   app hasn't attached or synced for 300 frames, the log says so.
5. **Every frame** (`xrEndFrame`): the gaze is located in VIEW space at the
   frame's display time. It counts if it is valid, tracked and forward. Its
   direction, plus the offsets and limited to `max_deg`, gives each eye's ring
   centre as view tangents. The eyes' orientations relative to the head (canted
   displays) are read from the runtime's `xrLocateViews` every 300 frames.

Controller tilt adds a set of its own to the same two calls, around these.

**When the rings move**: when the gaze is `min_move_deg` from where they are, at
most every `update_every_frames` frames, but at once for a jump of `jump_deg`.
While you turn your head with your eyes on a target, the gaze moves in head
space at the head's speed, so without the limit the masks would be redrawn every
frame. Without a gaze for `hold_ms` the fixed rings come back.

**The masks**: a mask is built, logged and saved as a PNG as always, with the
fixed centre. While a gaze is followed, it is redrawn around it before the
upload, and again at the end of `Vrs::prepare()` whenever the rings move, if a
pass used it in the last 90 frames (one that comes back into use later shows its
old rings for one frame). The nose-side stretch for `near` is measured from
where each eye looks, which covers the eyes turning inward for near things. In
each row only the tiles where one ring ends and the next begins are worked out,
and where a `radial` rate changes its direction. One move costs, at 3328x3328 per
eye on GitHub's build machine, 0.14 ms for the two eye masks and 0.29 ms with the
SSAO and water masks too (0.18 and 0.35 ms with `radial` rates);
`bitxr_eye_tests` prints it in every build's log. The upload and the runtime's
`xrLocateSpace` are not in that. With the centre at the fixed one, the result is
the fixed mask, apart from single tiles exactly on a ring's edge.

**Field of view** (`[fov]`): the ring centres are tangents in each eye's view,
and the masks are laid out with the tangents `xrLocateViews` hands DCS, after
`[fov]` has cut them, so the two agree with what DCS draws. The Geometry page's
preview draws the fixed mask; the mask tint and the blue border line in the
headset show the masks in use, so they follow the eyes.

**Latency**: the gaze is read at the end of frame N and shapes the masks frame
N+1 renders with, a frame later with the update limit. Soft VRS (coarser
shading, never lower resolution) makes that hard to see; a larger `inner_deg`
hides it entirely.

**Settings**: `eye-tracking.ini`, section `[eye]`, a file of its own like
`keyboard.ini` and `push-to-talk.ini`, read, watched and written like those.
`bitxr.ini.example` explains the keys. A value that can't be read is named in the
log and counts as the default. The shortcut is `eye_tracking` in `keyboard.ini`.

**Tests**: `bitxr_eye_tests` runs all of this but the D3D11 part offline, against
a fake runtime, also on Linux (see `tests/eye_tests.cpp`). `BITXR_HARNESS_EYE`
runs the real DLL.

## Building

Requires Visual Studio 2022/2026 (Build Tools is enough) with the C++ workload
and a Windows 10/11 SDK. CMake and Ninja from the VS install are used. These
are fetched at configure time: OpenXR headers (KhronosGroup/OpenXR-SDK
`release-1.1.63`, Apache-2.0), NVAPI (NVIDIA/nvapi, MIT) and MinHook
(TsudaKageyu/minhook v1.3.4, BSD-2-Clause).

```bat
build.bat
```

Output: `build\bitxr.dll`, `build\bitxr.json`, `build\BitXR.exe` (settings
app), `build\bitxr_harness.exe`. The settings app also fetches Dear ImGui
(ocornut/imgui v1.91.9, MIT).

Each release has two variants:

- **`BitXR.exe`**, the self-installing app (above): it carries the layer and
  installs it from Home.
- **`BitXR-<version>.msi`**, a Windows Installer package. Its app is built with
  `-DBITXR_MSI=ON`: no embedded layer, no Install, Update or Uninstall (Home
  says "Installed by the BitXR MSI installer"), no `--uninstall`.

Some antivirus programs may flag the self-installing `BitXR.exe` as
suspicious, because it carries the OpenXR layer DLL inside it, writes it to
disk and registers it in the registry. This is a heuristic guess, not a
detection of anything harmful. This is why releases should ship the MSI installer: it installs the
same files and registry entry through Windows Installer, which is the standard way
to install software on Windows. It records everything it adds and removes it
cleanly on uninstall.

```bat
build.bat msi
build.bat all
```

`msi` builds the MSI variant in `build-msi\` and packs
`build-msi\BitXR-<version>.msi` with WiX Toolset 3 (found through `%WIX%` or
its default folder), from `installer\bitxr.wxs` and `bitxr.wxl`. `all` builds
both variants.

GitHub builds the MSI too, on a clean machine
([build.yml](../.github/workflows/build.yml)), for every push to `main` and
every `v*` tag. The MSI and its SHA-256 are on the run's page, under Artifacts.
Release that file rather than one built on a PC, so that anyone can trace it to
the code it came from.

## Testing without a headset

`bitxr_harness.exe` loads the layer on top of a fake OpenXR runtime backed by a
real D3D11 device and drives frames the way DCS would. It checks that the
recommended size, swapchains, views and pixels reach the runtime unchanged and
that the app's D3D11 state is not disturbed. It writes crops as BMP files.

```bat
set BITXR_CONFIG=none
build\bitxr_harness.exe build\bitxr.dll build
build\bitxr_harness.exe build\bitxr.dll build double-wide
```

| Variable | Effect |
| --- | --- |
| `BITXR_CONFIG` | Ini the layer reads instead of the real one; `none` = defaults. |
| `BITXR_HARNESS_PD` | The fake app renders at this multiple of the recommended size (DCS pixel density). |
| `BITXR_HARNESS_VRS=1` | VRS check (needs an NVIDIA GPU with VRS): draws a per-pixel hash pattern into an eye-size render target with depth, reads it back, and verifies that neighbouring pixels are distinct in the centre, identical in horizontal pairs in the mid ring (2x1), identical in 2x2 blocks in the corner, and that a pass without depth stays at full rate. |
| `BITXR_HARNESS_OVERLAY=1` | Use with an ini that has `vrs_debug=1`: expects the centre untouched and the corners tinted. |
| `BITXR_HARNESS_FRAMES` | Number of frames (for the stats line). |
| `BITXR_HARNESS_PTT=1` | Push-to-talk: presses controller buttons in the fake runtime, changes the aircraft and its bindings in a made-up DCS folder, and checks the events and the held key. Harness runs never send real keys. |
| `BITXR_HARNESS_FULLBMP=1` | Also write each eye's whole image. |
| `BITXR_HARNESS_EYE=1` | Eye tracking: the fake runtime offers `XR_EXT_eye_gaze_interaction` and a gaze the test moves (ahead, 20 degrees right and 5 down, lost for 10 frames, back), and the test rewrites `eye-tracking.ini` while frames run (tracking off, then on). Checks that the extension is asked for in one instance creation, that the layer's action set goes with the app's attach and sync, that the log shows the rings following, falling back, switching off and following again, and that the gaze isn't located while tracking is off. `=refused`: the runtime refuses the extension; the instance is created a second time without it and the action calls pass through. `=noattach`: the app never attaches or syncs; the log says so once and the layer attaches nothing. `=off`: `tracking=0` when the app starts; one instance creation without the extension, attach and sync reach the runtime as the app made them, and the gaze is never located. |

`bitxr_eye_tests.exe` needs neither a GPU nor the layer: it tests eye
tracking's maths, the gaze mask against the exact formula and the fixed mask,
when the rings move, hold and fall back, the settings, and the OpenXR side against a strict fake runtime, off,
switched in flight, refused at each step, and together with controller tilt. It
prints the cost of one gaze move. It also builds and runs on Linux; the first
lines of `tests/eye_tests.cpp` have the command. `bitxr_eye_windows_tests.exe`
covers what needs Windows: `eye-tracking.ini`, its live reload, the shortcut and
what it writes, and the status for the app. GitHub runs both after every build.

## Installing

The settings app installs the layer: `BitXR.exe` carries the DLL, its
manifest and the example ini, so it is the only file to ship. Start it and
click **Install** on Home. No admin rights are needed; everything goes under
your user account:

- `%LOCALAPPDATA%\BitXR\layer\bitxr.dll`, `bitxr.json` and
  `bitxr.ini.example`, the layer;
- `%LOCALAPPDATA%\BitXR\BitXR.exe`, a copy of the app;
- `%LOCALAPPDATA%\BitXR\bitxr.ini`, from `bitxr.ini.example` if there is none;
  an existing one is kept and brought up to date (see below);
- the manifest under `HKCU\Software\Khronos\OpenXR\1\ApiLayers\Implicit`
  (enabled), replacing any other BitXR registration there;
- a `BitXR` Start menu shortcut and an Apps & features entry.

The MSI (from 0.7.5) installs for the whole PC, so Windows asks for administrator
permission: `BitXR.exe` in `Program Files\BitXR`, the layer's three files in
`Program Files\BitXR\layer`, the manifest under
`HKLM\Software\Khronos\OpenXR\1\ApiLayers\Implicit`, a Start menu shortcut,
plus `HKLM\Software\BitXR`, which marks an MSI install (`HKCU\Software\BitXR`
for an MSI up to 0.6.8, which was per user). With that key present, either
variant of the app shows "Installed by
the BitXR MSI installer" on Home and refuses to install or uninstall: updates come
from a newer MSI (a major upgrade; `REINSTALLMODE=emus`, so the same version
too), removal from Apps & features. Turning the layer off and on in the app
then changes a value in HKLM, for which the app asks for permission. The MSI also
takes over a self-installed BitXR of the user who runs it: it removes its
registration under HKCU, its files, its Apps & features entry and its
shortcut, and an old oxring registration, entry and shortcut. An MSI up to
0.6.8 has to be uninstalled first; the new one says so. The MSI doesn't touch
`bitxr.ini`, and uninstall keeps it.

Neither installer replaces `bitxr.ini`. When the app or DCS starts, a
`bitxr.ini` made from another example than the installed one is merged with
it, key by key (`src/ini_merge.h`): the result is the new example with the
values the user had changed; a value that still was the old example's default
becomes the new default. `bitxr.ini.base` is the example the file was made
from, `bitxr.ini.bak` the file as it was before the merge, and the log lists
what was added, updated, kept and dropped. (A `bitxr.ini.old` that an MSI up
to 0.6.8 set aside still has its settings carried over.) Both leave
`push-to-talk.ini` (the push-to-talk switch, key and aircraft) and
`keyboard.ini` alone.

`-dTest=1` builds a test MSI that uses scratch
registry keys and folders named `bitxr-msi-test`, so it never touches a real
install.

When the app carries a different build than the installed one (and not an
older version, by the installed DLL's version), Home offers **Update**, which
keeps the layer's enabled state. An install without the app copy or the Apps &
features entry (from `install.ps1`) gets **Finish**, which adds them.
**Uninstall** (or Apps & features, which runs `BitXR.exe --uninstall`)
removes all of the above except the inis and the log. Both need DCS closed,
since DCS keeps the DLL loaded. Files that other OpenXR apps still hold are
renamed to `*.old` and deleted by the next install.

BitXR was called oxring up to version 0.4.0. When the registered layer is the
old `oxring.json`, Home offers **Update from oxring**. Both install and uninstall
remove what oxring left: its OpenXR registration, `layer\oxring.dll` and
`oxring.json`, `oxring_ui.exe`, its Start menu shortcut and its Apps & features
entry. The old folder keeps `oxring.ini` and `oxring.log`. For tests,
`BITXR_UI_LEGACY_DIR` (or `<sandbox>\oxring-legacy` when sandboxed) stands in
for the old folder.

The scripts do the same without the app (no shortcut or Apps & features entry):

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install.ps1
```

It copies the DLL and manifest to `%LOCALAPPDATA%\BitXR\layer`, creates
`%LOCALAPPDATA%\BitXR\bitxr.ini` from `bitxr.ini.example` if missing, and
adds the manifest under
`HKCU\Software\Khronos\OpenXR\1\ApiLayers\Implicit`. Undo with
`scripts\uninstall.ps1`. To turn the layer off without uninstalling, set its
registry value to 1 (that is what "disabled" means for an implicit layer), or
set the environment variable `DISABLE_XR_APILAYER_NIR_BITXR=1`; either way
the loader never loads the DLL. `vrs=0` in the ini keeps it loaded, for live
A/B comparison; it is idle (a few atomic loads per render-target bind) only
if the `[effects]` switches (`ssao_foveate`, `water_foveate`, `ssao_off`,
`water_off`, `sslr_off`) are off as well, since those passes ignore `vrs=`.

After a rebuild, click **Update** in the new `build\BitXR.exe`, or run
`install.ps1` again (DCS must be closed).

## Settings app

`build\BitXR.exe` is a small window for the everyday switches; everything
else stays in the ini.

- **Home:** status (installed, layer on/off, DCS running, and while DCS runs
  the per-eye size, fps and VRS state from the log), **Install** (see
  Installing), then the **Enable the BitXR OpenXR layer** switch (the registry
  value above; takes effect the next time DCS starts) with **Update** and
  **Uninstall**.
- **Geometry:** the **Turn on** switch next to the title is `vrs=` (live). One
  card holds a preview of both eyes with a colour legend, a **Show mask
  in headset** switch (`vrs_debug`, the rate tint in the headset, live) and sliders for
  `[mask.binocular]`: **Full detail** (`inner_deg`), **VRS x2**
  (`outer_deg`), **VRS x4** (`edge_deg`), **Vertical offset** (`center_y_deg`), **Horizontal offset** (`center_x_deg`)
  and **Instrument panel distance** (`near`). The rates stay in the ini. It uses
  your headset's field of view from the log once DCS has run with BitXR, Quest 3
  values until then. **Reset to defaults** puts the mask back to BitXR's
  defaults.
- **Effects:** **Foveate SSAO and water** (`ssao_foveate` and `water_foveate`
  together), **Turn off SSAO** (`ssao_off`), **Adaptive** (`adaptive`, with a badge
  from the log: NORMAL, PERFORMANCE while stepped down, SSAO OFF while stage 2
  skips SSAO; the switch covers both stages, and `adaptive_ssao_off=0` in the
  ini keeps it to the first) and **Show
  mask in headset** (`show_border`). All live.

- **Eye tracking**: the **Turn on** switch is `tracking` in
  `eye-tracking.ini` (live). **Now:** says what the layer is doing, from its shared memory: following your eyes, no gaze right now, the
  runtime offers no eye gaze (with what to switch on for a Steam Frame), waiting
  for DCS's controls, or that DCS isn't running. The preview shows the rings
  around straight ahead. **Same sizes as the geometry rings** leaves `inner_deg`,
  `outer_deg` and `edge_deg` empty; off, the three sliders set them.
  The shortcut is on the Keyboard page.

Every change is written to the ini straight away (only the keys that changed,
comments are kept), so the layer picks it up live. If you edit the ini by hand
while the app is open, the app reloads it.

For tests, `BITXR_CONFIG`, `BITXR_LOG` and `BITXR_UI_REGKEY` (a key under
HKCU instead of the OpenXR one) point it elsewhere, `BITXR_UI_SANDBOX=<dir>`
makes Install put its files and shortcut in that folder and its Apps & features
entry under `HKCU\Software\bitxr-ui-test\Uninstall`, and
`--page geometry|ssao --screenshot out.png [--scroll n] [--click x,y ...]` renders,
clicks and saves the window, then exits.

## Settings

`%LOCALAPPDATA%\BitXR\bitxr.ini`, read when the app creates its OpenXR
instance. See [bitxr.ini.example](../bitxr.ini.example). Push-to-talk has its own
`push-to-talk.ini` next to it, which the app makes with the first change and
installs keep. With `BITXR_CONFIG` set, it is that path plus `.ptt`.

The inis are also reloaded live: save one while flying and every key except
those in `[games]` takes effect on the next frame (`vrs=0` vs `vrs=1` for A/B comparison).
A background thread waits on Windows folder-change notifications, so there is
no polling; the render thread checks one atomic counter per frame.

| Key | Default | Meaning |
| --- | --- | --- |
| `[games]` | `dcs=all` | A line per game: part of the exe or app name (`*` = any other game) = the features it gets, by the settings app's page names, such as `some_game=field of view, overlay`. Geometry and effects only ever run in DCS. Replaces `apps`, whose names carry over with `all`. |
| `stats_interval_sec` | `0` | Seconds between stats lines in the log; 0 = off. |
| `vrs` | `1` | Foveated VRS on the main eye passes. |
| `vrs_require_depth` | `1` | Only passes with a depth buffer get VRS. |
| `vrs_array_targets` | `1` | Also VRS eye-size passes that render into one slice of a texture array (DCS's main geometry pass). Eyes are told apart by depth buffer. |
| `downsample` | `0` | 1 = when DCS renders an eye larger than `downsample_scale` x the recommended size, resample it to that size (area-correct Lanczos) and send the smaller image. FOV unchanged; nothing happens when DCS renders at or below it. Live. |
| `downsample_scale` | `0.667` | Downsampling target as a fraction of the runtime's recommended per-eye size. |
| `dump_frame` | `0` | Change to a new non-zero value to save the left eye as PNG next to the log (DCS's image, and the downsampled one when downsampling). One short stutter. |
| `vrs_trace` | `0` | 1 / 2: log every render-target bind of the next 1 / 3 frames (order, size, formats, depth, debug names, context, VRS decision). 3: per-pass GPU timing for as long as it stays 3. |
| `vrs_skip` | `[RG8+RG8+RG8],[RG8+RG8+RG8+RG16F],[RGBA16F] depth=[D24S8],[R8] depth=[D32FS8]` | Pass types that never get VRS: comma-separated substrings of the pass type as `vrs_cycle` logs it (`[colour formats] depth=[format]`, case ignored). The default is DCS's 3-target geometry pass that draws water (4 targets with DLAA, which adds motion vectors), which flickers badly with VRS and costs ~0.1 ms, and (with MSAA) its per-sample edge lighting pass on the D24S8 stencil buffer, whose edges break up with VRS, and an eye-size one-channel pass (R8 on the D32FS8 depth buffer) whose fine noise turns into moire with VRS. Empty = skip nothing. |
| `vrs_cycle`, `vrs_cycle_sec` | `0`, `2` | Diagnostic: VRS on one pass type at a time (step 0 = none, then each distinct target/depth format combination that qualifies), `vrs_cycle_sec` seconds each, on repeat. The step number is drawn in yellow in each eye, in the same viewing direction so the two fuse; the log says which pass type each number is. |
| `vrs_debug` | `0` | Tint the image by rate: clear 1x1, blue 2x1, green 1x2, yellow 2x2, orange 4x2/2x4, red 4x4. |
| `vrs_debug_alpha` | `0.12` | Opacity of that tint (4x rates get 1.25-1.5x this). |

The mask's shape is in `[mask.binocular]`:

| Key | Default | Meaning |
|---|---|---|
| `inner_deg`, `outer_deg` | `20`, `29` | Ring radii in degrees from the ring centre. 0 to 80. |
| `edge_deg`, `edge_rate` | `40`, `4x4` | Third ring: beyond `edge_deg`, `edge_rate`. 90 = off. |
| `mid_rate`, `far_rate` | `2x1`, `2x2` | `1x1`, `radial`, `1x2` (full horizontal, half vertical), `2x1`, `2x2`, `4x2`, `2x4` or `4x4` (radial in the far ring means 4x2/2x4/4x4). |
| `center_y_deg` | `-13` | Ring centre, degrees above straight ahead (negative = below). -45 to 45. |
| `center_x_deg` | `0` | Ring centre, degrees right of straight ahead (negative = left), the same way in both eyes. -45 to 45. |
| `near` | `0.35` | Nearest distance in metres that gets the same rate in both eyes. Smaller = wider full-rate region towards the nose. 0.2 to 100. |

SSAO and water are in `[effects]` (all live):

| Key | Default | Meaning |
|---|---|---|
| `ssao_foveate`, `water_foveate` | `1`, `1` | Foveate SSAO / water with the soft mask (see Effects: SSAO and water). |
| `ssao_off`, `water_off` | `0`, `0` | Skip the pass and clear its target. Wins over the foveate key. |
| `sslr_off` | `0` | Skip SSLR's four half-size passes per eye and the compute work that makes their target's mips, and clear it. Also skipped while stepped down. |
| `mid_rate`, `far_rate`, `edge_rate` | `1x2`, `2x2`, `4x4` | The foveated effects' rates in the mask's rings, apart from the geometry passes' (same values as in `[mask.binocular]`). |
| `perf_inner_rate`, `perf_mid_rate`, `perf_far_rate`, `perf_edge_rate` | `1x2`, `2x2`, `2x4`, `4x4` | The same while Adaptive has stepped down, the first inside `inner_deg`. |
| `perf_force` | `0` | 1: those rates all the time, whatever the GPU load; Adaptive waits. |
| `show_border` | `0` | Blue lines in the headset where foveated SSAO and water get coarser, orange while stepped down and grey while adaptive has SSAO off. Works with `vrs=0` too. |
| `adaptive` | `1` | Step the soft mask one rate coarser while the GPU is busy. |
| `adaptive_load_high`, `adaptive_load_low` | `94`, `92` | GPU utilization (%) to step down above, and to step back up below (counting what stepping down saved). |
| `adaptive_quiet_sec` | `1` | How long load plus saving must stay low (from a second after the switch) before stepping back. Raise it if SSAO goes back and forth too often. |
| `adaptive_ssao_off` | `1` | Stage 2: skip SSAO too when stepping down isn't enough; back once there's room for it, as above. |

The older fraction keys `inner`, `outer` and `center_y` still work when the
degree keys aren't set (fractions of a Quest 3 view, half-FOV 0.922 in
tangents); the settings app rewrites them as degrees. `vrs_mask`,
`[mask.radial]` and the old flat `vrs_inner`, `vrs_outer`, ... keys in
`[bitxr]` are no longer read; the settings app removes them from the ini.

## Log

`%LOCALAPPDATA%\BitXR\bitxr.log`. It records the settings, the swapchains DCS
creates, the hooked functions, each shading-rate image it builds, and the
first 60 eye-size render-target binds with the decision for each
(`vrs: bind 1: 3072x3216 tex ... depth=1 ctx ... -> VRS on, left eye (swapchain image)`),
which shows whether the heuristic is catching DCS's passes and which eye each
one was given.

With `stats_interval_sec` set, it also writes one line per interval:

```
stats 10.0s: per-eye 3994x4181 | vrs on, 6.0 passes/frame | 720 frames (72.0 fps)
```

`per-eye` is the rect DCS submitted (so its pixel density shows up there).
`passes/frame` counts render-target binds that got VRS.

### Per-pass GPU timing (`vrs_trace=3`)

While `vrs_trace=3`, the layer puts a D3D11 timestamp query into DCS's own
command stream at every render-target bind. A pass's GPU time is the gap from
its bind to the next bind on the same context (the last one ends at
`xrEndFrame`), so work without a bind of its own (compute, copies) counts
towards the pass before it, and GPU idle time inside a pass counts too.
Results are read back a few frames later without waiting. Per pass type (size,
formats, depth, debug names if DCS set any, VRS on or full rate) the times are
summed over the interval (`stats_interval_sec`, or 10 s if that is 0):

```
timing 10.0s: 720 frames (0 dropped); GPU time between binds per frame avg/min/max 9.80/9.10/12.40 ms; 1 context(s), 0 deferred
timing:  ms/frame  min/max in frames with it   share  binds/frame  in % of frames  pass type
timing:    3.210     2.900 / 4.100              32.7%       2.0       100%        eye 3328x3272 x1 [RGBA16F] depth=[D32F] VRS
```

`ms/frame` = the type's summed time / frames; `share` = the type's summed time
/ the summed time of all passes. Flip `vrs` between 0 and 1 while it runs to
see a pass type move between "VRS" and "full rate". This costs a little CPU and
GPU while it is on; at any other value no queries exist and the hook does no
extra work. Set `vrs_trace` back to 0 to stop (a last summary is logged).

## Notes for DCS

- Suggested start: MSAA off, PD 1.3 to 1.5, `vrs=1`, `stats_interval_sec=10`.
  Then compare per-pass GPU times with `vrs_trace=3` while flipping `vrs`
  between 0 and 1 (the ini reloads live), and tune the rings with `vrs_debug=1`.
- Quad views is not supported; BitXR only handles primary stereo.

## Status

Version 0.7.5. Flown in DCS on VDXR, Quest 3 and an RTX 5080: with the binocular
mask, VRS saves about 5 to 8% of GPU time with no visible artefacts. The offline
harness checks VRS pixel by pixel. Open questions:

- Deferred contexts: the hook catches them, but NVAPI VRS on deferred contexts
  is untested.
- Post-processing that renders at eye size with a depth buffer bound would get
  VRS too.
- Interaction with other layers that hook D3D11, such as ReShade.

