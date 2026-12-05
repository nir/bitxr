# oxring

An OpenXR API layer for Windows that adds **foveated variable rate shading**
to a D3D11 VR app (DCS World) on NVIDIA GPUs, via NVAPI. DCS's main 3D passes
are shaded at full rate in the middle of each eye and at coarser rates towards
the edges.

The plan: turn MSAA off, raise DCS's in-game pixel density, and get MSAA-like
quality where you look for less than MSAA costs, with the periphery paying for
it.

By default oxring does not touch resolution. The size DCS is told, the
swapchains, the views and the pixels DCS renders all go to the runtime exactly
as DCS made them; DCS's own pixel density setting alone decides the render
size, and the runtime (Virtual Desktop) resamples whatever it gets. With
`downsample=1`, eyes DCS renders larger than `downsample_scale` x the
recommended size are shrunk to that size by oxring (area-correct filter) and
the smaller images are sent instead; the size DCS is told never changes. (The
earlier upscaling version is tagged `upscale-v0.3`.)

Built for DCS World on Virtual Desktop's OpenXR runtime (VDXR), Quest 3, RTX
5080, but nothing in it is specific to that setup beyond D3D11, NVIDIA and
stereo views.

## How it works

| OpenXR call | What oxring does |
| --- | --- |
| `xrCreateSession` | Takes the app's D3D11 device, initialises NVAPI and checks for VRS support, and installs the render-target hooks. Non-D3D11 sessions pass through. |
| `xrCreateSwapchain` | Passes the request through unchanged and remembers the images (only used by the debug overlay). |
| `xrLocateViews` | Takes each eye's FOV to find where the eye's centre falls in its image (VD's FOV is asymmetric). |
| `xrReleaseSwapchainImage` | With `vrs_debug=1`, tints the image by shading rate before handing it on. |
| `xrBeginFrame` / `xrEndFrame` | Whole-frame GPU timing for the stats line; reads the per-eye image size from the projection views; builds the shading-rate images. The frame is passed on unchanged. |

### The VRS hook

oxring hooks `ID3D11DeviceContext::OMSetRenderTargets` and
`OMSetRenderTargetsAndUnorderedAccessViews`: the functions in d3d11.dll, with
MinHook. (Patching the context's vtable doesn't stick: the D3D11 runtime
rewrites those entries itself, for example after `SwapDeviceContextState`.)
When DCS binds a render target whose size is exactly the per-eye image (or a
side-by-side pair) and, by default, a depth buffer, the hook binds a
shading-rate image with `NvAPI_D3D11_RSSetShadingRateResourceView` and enables
it with `NvAPI_D3D11_RSSetViewportsPixelShadingRates`. Any other render target
(shadow maps, UI, most post-processing) turns it off again.

The shading-rate image has one byte per 16x16 tile, in three rings
(`inner_deg`, `outer_deg` in `[mask.binocular]`, degrees from the ring centre):

| Ring | Default rate |
| --- | --- |
| inside `inner_deg` (20°) | 1x1 |
| between | 1x2 (full horizontal, half vertical resolution) |
| outside `outer_deg` (29°) | 2x2 |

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

The `vrs: bind` log lines say which rule decided each pass.

`vrs_debug=1` tints the image sent to VD by rate so the rings can be tuned in
the headset. That overlay is the only time oxring writes to DCS's images, and
its own draws never use VRS.

Apps whose exe name or OpenXR application name don't match `apps` see the layer
as a pure passthrough (it doesn't even hook their calls).

## Building

Requires Visual Studio 2022/2026 (Build Tools is enough) with the C++ workload
and a Windows 10/11 SDK. CMake and Ninja from the VS install are used. These
are fetched at configure time: OpenXR headers (KhronosGroup/OpenXR-SDK
`release-1.1.63`, Apache-2.0), NVAPI (NVIDIA/nvapi, MIT) and MinHook
(TsudaKageyu/minhook v1.3.4, BSD-2-Clause).

```bat
build.bat
```

Output: `build\oxring.dll`, `build\oxring.json`, `build\oxring_ui.exe` (settings
app), `build\oxring_harness.exe`. The settings app also fetches Dear ImGui
(ocornut/imgui v1.91.9, MIT).

## Testing without a headset

`oxring_harness.exe` loads the layer on top of a fake OpenXR runtime backed by a
real D3D11 device and drives frames the way DCS would. It checks that the
recommended size, swapchains, views and pixels reach the runtime unchanged and
that the app's D3D11 state is not disturbed. It writes crops as BMP files.

```bat
set OXRING_CONFIG=none
build\oxring_harness.exe build\oxring.dll build
build\oxring_harness.exe build\oxring.dll build double-wide
```

| Variable | Effect |
| --- | --- |
| `OXRING_CONFIG` | Ini the layer reads instead of the real one; `none` = defaults. |
| `OXRING_HARNESS_PD` | The fake app renders at this multiple of the recommended size (DCS pixel density). |
| `OXRING_HARNESS_VRS=1` | VRS check (needs an NVIDIA GPU with VRS): draws a per-pixel hash pattern into an eye-size render target with depth, reads it back, and verifies that neighbouring pixels are distinct in the centre, identical in horizontal pairs in the mid ring (2x1), identical in 2x2 blocks in the corner, and that a pass without depth stays at full rate. |
| `OXRING_HARNESS_OVERLAY=1` | Use with an ini that has `vrs_debug=1`: expects the centre untouched and the corners tinted. |
| `OXRING_HARNESS_FRAMES` | Number of frames (for the stats line). |
| `OXRING_HARNESS_FULLBMP=1` | Also write each eye's whole image. |

## Installing

The settings app installs the layer: `oxring_ui.exe` carries the DLL, its
manifest and the example ini, so it is the only file to ship. Start it and
click **Install** on Home. No admin rights are needed; everything goes under
your user account:

- `%LOCALAPPDATA%\oxring\layer\oxring.dll` and `oxring.json`, the layer;
- `%LOCALAPPDATA%\oxring\oxring_ui.exe`, a copy of the app;
- `%LOCALAPPDATA%\oxring\oxring.ini`, from `oxring.ini.example`, only if missing;
- the manifest under `HKCU\Software\Khronos\OpenXR\1\ApiLayers\Implicit`
  (enabled), replacing any other oxring registration there;
- an `oxring` Start menu shortcut and an Apps & features entry.

When the app carries a different build than the installed one (and not an
older version, by the installed DLL's version), Home offers **Update**, which
keeps the layer's enabled state. An install without the app copy or the Apps &
features entry (from `install.ps1`) gets **Finish**, which adds them.
**Uninstall** (or Apps & features, which runs `oxring_ui.exe --uninstall`)
removes all of the above except the ini and the log. Both need DCS closed,
since DCS keeps the DLL loaded. Files that other OpenXR apps still hold are
renamed to `*.old` and deleted by the next install.

The scripts do the same without the app (no shortcut or Apps & features entry):

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install.ps1
```

It copies the DLL and manifest to `%LOCALAPPDATA%\oxring\layer`, creates
`%LOCALAPPDATA%\oxring\oxring.ini` from `oxring.ini.example` if missing, and
adds the manifest under
`HKCU\Software\Khronos\OpenXR\1\ApiLayers\Implicit`. Undo with
`scripts\uninstall.ps1`. To turn the layer off without uninstalling, set its
registry value to 1 (that is what "disabled" means for an implicit layer), or
set the environment variable `DISABLE_XR_APILAYER_NIR_OXRING=1`; either way
the loader never loads the DLL. `vrs=0` in the ini keeps it loaded but idle
(two atomic loads per render-target bind), for live A/B comparison.

After a rebuild, click **Update** in the new `build\oxring_ui.exe`, or run
`install.ps1` again (DCS must be closed).

## Settings app

`build\oxring_ui.exe` is a small window for the everyday switches; everything
else stays in the ini.

- **Home:** status (installed, layer on/off, DCS running, and while DCS runs
  the per-eye size, fps and VRS state from the log), **Install** (see
  Installing), then the **Enable the oxring OpenXR layer** switch (the registry
  value above; takes effect the next time DCS starts) with **Update** and
  **Uninstall**.
- **Foveation:** the **Turn on** switch next to the title is `vrs=` (live). One
  card holds a preview of both eyes with a colour legend, a **Show mask
  in headset** switch (`vrs_debug`, the rate tint in the headset, live) and sliders for
  `[mask.binocular]`: **Full detail** (`inner_deg`), **VRS x2**
  (`outer_deg`), **Vertical offset** (`center_y_deg`) and **Instrument panel distance**
  (`near`). The rates stay in the ini. It uses your headset's
  field of view from the log once DCS has run with oxring, Quest 3 values until
  then. **Reset to defaults** puts the mask back to oxring's defaults.

Every change is written to the ini straight away (only the keys that changed,
comments are kept), so the layer picks it up live. If you edit the ini by hand
while the app is open, the app reloads it.

For tests, `OXRING_CONFIG`, `OXRING_LOG` and `OXRING_UI_REGKEY` (a key under
HKCU instead of the OpenXR one) point it elsewhere, `OXRING_UI_SANDBOX=<dir>`
makes Install put its files and shortcut in that folder and its Apps & features
entry under `HKCU\Software\oxring-ui-test\Uninstall`, and
`--page foveation --screenshot out.png [--scroll n] [--click x,y ...]` renders,
clicks and saves the window, then exits.

## Settings

`%LOCALAPPDATA%\oxring\oxring.ini`, read when the app creates its OpenXR
instance. See [oxring.ini.example](oxring.ini.example).

The ini is also reloaded live: save it while flying and every key except
`apps` takes effect on the next frame (`vrs=0` vs `vrs=1` for A/B comparison).
A background thread waits on Windows folder-change notifications, so there is
no polling; the render thread checks one atomic counter per frame.

| Key | Default | Meaning |
| --- | --- | --- |
| `apps` | `DCS` | Comma-separated substrings matched against exe and app name. `*` = all. |
| `stats_interval_sec` | `0` | Seconds between stats lines in the log; 0 = off. |
| `vrs` | `1` | Foveated VRS on the main eye passes. |
| `vrs_require_depth` | `1` | Only passes with a depth buffer get VRS. |
| `vrs_array_targets` | `1` | Also VRS eye-size passes that render into one slice of a texture array (DCS's main geometry pass). Eyes are told apart by depth buffer. |
| `downsample` | `0` | 1 = when DCS renders an eye larger than `downsample_scale` x the recommended size, resample it to that size (area-correct Lanczos) and send the smaller image. FOV unchanged; nothing happens when DCS renders at or below it. Live. |
| `downsample_scale` | `0.667` | Downsampling target as a fraction of the runtime's recommended per-eye size. |
| `dump_frame` | `0` | Change to a new non-zero value to save the left eye as PNG next to the log (DCS's image, and the downsampled one when downsampling). One short stutter. |
| `vrs_trace` | `0` | 1 / 2: log every render-target bind of the next 1 / 3 frames (order, size, formats, depth, debug names, context, VRS decision). 3: per-pass GPU timing for as long as it stays 3. |
| `vrs_skip` | `[RG8+RG8+RG8],[RGBA16F] depth=[D24S8]` | Pass types that never get VRS: comma-separated substrings of the pass type as `vrs_cycle` logs it (`[colour formats] depth=[format]`, case ignored). The default is DCS's 3-target geometry pass that draws water, which flickers badly with VRS and costs ~0.1 ms, and (with MSAA) its per-sample edge lighting pass on the D24S8 stencil buffer, whose edges break up with VRS. Empty = skip nothing. |
| `vrs_cycle`, `vrs_cycle_sec` | `0`, `2` | Diagnostic: VRS on one pass type at a time (step 0 = none, then each distinct target/depth format combination that qualifies), `vrs_cycle_sec` seconds each, on repeat. The step number is drawn in yellow in each eye, in the same viewing direction so the two fuse; the log says which pass type each number is. |
| `vrs_debug` | `0` | Tint the image by rate: clear 1x1, blue 2x1, green 1x2, yellow 2x2, orange 4x2/2x4, red 4x4. |
| `vrs_debug_alpha` | `0.12` | Opacity of that tint (4x rates get 1.25-1.5x this). |

The mask's shape is in `[mask.binocular]`:

| Key | Default | Meaning |
|---|---|---|
| `inner_deg`, `outer_deg` | `20`, `29` | Ring radii in degrees from the ring centre. 0 to 80. |
| `mid_rate`, `far_rate` | `1x2`, `2x2` | `1x1`, `radial`, `1x2` (full horizontal, half vertical), `2x1`, `2x2`, `4x2`, `2x4` or `4x4` (radial in the far ring means 4x2/2x4/4x4). |
| `center_y_deg` | `-13` | Ring centre, degrees above straight ahead (negative = below). -45 to 45. |
| `near` | `0.35` | Nearest distance in metres that gets the same rate in both eyes. Smaller = wider full-rate region towards the nose. 0.2 to 100. |

The older fraction keys `inner`, `outer` and `center_y` still work when the
degree keys aren't set (fractions of a Quest 3 view, half-FOV 0.922 in
tangents); the settings app rewrites them as degrees. `vrs_mask`,
`[mask.radial]` and the old flat `vrs_inner`, `vrs_outer`, ... keys in
`[oxring]` are no longer read; the settings app removes them from the ini.

## Log

`%LOCALAPPDATA%\oxring\oxring.log`. It records the settings, the swapchains DCS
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
- Quad views is not supported; oxring only handles primary stereo.

## Status

Version 0.3. Verified with the offline harness only (VRS checked pixel by
pixel on an RTX 5080). Not yet run against VDXR or DCS. Open questions:

- Whether DCS's main passes match the heuristic (eye-size render target plus
  depth). The `vrs: bind` log lines answer this.
- Deferred contexts: the hook catches them, but NVAPI VRS on deferred contexts
  is untested.
- Post-processing that renders at eye size with a depth buffer bound would get
  VRS too.
- Interaction with other layers that hook D3D11 (ReShade is installed here).

## Prior art

[OpenXR Toolkit](https://github.com/mbucchia/OpenXR-Toolkit) by Matthieu
Bucchianeri had foveated rendering via VRS and is unmaintained. oxring borrows
the general approach but no code.

## License

MIT, see [LICENSE](LICENSE).
