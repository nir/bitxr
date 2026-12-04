# oxring

An OpenXR API layer for Windows that makes a D3D11 VR app (DCS World) render
at a lower per-eye resolution and upscales each eye back to the runtime's
requested size just before the frame is submitted.

Built for DCS World on Virtual Desktop's OpenXR runtime (VDXR), Quest 3, RTX
5080, but nothing in it is specific to that setup beyond D3D11 and stereo views.

## Why

Virtual Desktop encodes the stream at a fixed fraction of the submitted
resolution. At the Godlike preset (about 3072x3216 per eye) the encoded stream
lands near the Quest 3 panel's native 2064x2208, so rendering DCS natively at
Godlike spends a lot of GPU on pixels that never reach the headset. oxring lets
DCS render at, for example, 2048x2144 per eye and upscales to 3072x3216 with a
cheap shader, so VD still gets the size it asked for.

## How it works

| OpenXR call | What oxring does |
| --- | --- |
| `xrEnumerateViewConfigurationViews` | For primary stereo, replaces the recommended per-eye size with `render_scale` x the runtime's size (or `render_width`/`render_height`). FOV is not touched. |
| `xrCreateSession` | Grabs the app's D3D11 device and sets up the upscaler. Non-D3D11 sessions pass through. |
| `xrCreateSwapchain` | For colour swapchains, adds `SAMPLED` usage so the layer can read them, and tracks their images. |
| `xrAcquire/ReleaseSwapchainImage` | Remembers which image the app last released. |
| `xrEndFrame` | For every projection view that uses a tracked swapchain: upscales the app's image into a full-size runtime swapchain owned by the layer, then rewrites the view's swapchain and `imageRect` to point at it. |

Upscaling runs on the app's immediate context inside a private
`ID3DDeviceContextState`, so the app's D3D11 pipeline state is left untouched.

The upscaler is two passes:

1. Catmull-Rom bicubic (9 bilinear taps), clamped to the 2x2 source
   neighbourhood to avoid ringing, and clamped to the view's rect so a
   double-wide swapchain never bleeds one eye into the other.
2. Contrast-adaptive sharpening (strength from `sharpness`, skipped at 0).

The path is chosen per view from the scale it needs (output / DCS size):

| Scale | Path | Cost on RTX 5080 (both eyes, harness) |
| --- | --- | --- |
| within `passthrough_tolerance` of 1 | DCS's image is submitted untouched; the runtime resamples it anyway when encoding | 0 |
| > 1 | Catmull-Rom + sharpen, as above | ~0.45 ms at x1.5 and x1.25 |
| < 1 | Separable two-pass Lanczos-2 whose kernel is stretched by the ratio, so every source texel contributes and nothing aliases | ~0.60 ms at x0.83, ~0.72 ms at x0.75 |

Apps whose exe name or OpenXR application name don't match `apps` see the layer
as a pure passthrough (it doesn't even hook their calls).

## Building

Requires Visual Studio 2022/2026 (Build Tools is enough) with the C++ workload
and a Windows 10/11 SDK. CMake and Ninja from the VS install are used. OpenXR
headers are fetched at configure time from KhronosGroup/OpenXR-SDK
(`release-1.1.63`).

```bat
build.bat
```

Output: `build\oxring.dll`, `build\oxring.json`, `build\oxring_harness.exe`.

## Testing without a headset

`oxring_harness.exe` loads the layer on top of a fake OpenXR runtime backed by a
real D3D11 device, drives two frames the way DCS would, and checks that the
recommended size was reduced, the views were redirected to a full-size
swapchain, the pixels match the source pattern, and the app's D3D11 state was
not disturbed. It writes before/after crops as BMP files.

```bat
set OXRING_CONFIG=none
build\oxring_harness.exe build\oxring.dll build
build\oxring_harness.exe build\oxring.dll build double-wide
```

(`OXRING_CONFIG` points the layer at an alternate ini; `none` means defaults.)

## Installing

Registering an implicit layer changes what every OpenXR app on the machine
loads, so this is a script you run yourself:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install.ps1
```

It copies the DLL and manifest to `%LOCALAPPDATA%\oxring\layer`, creates
`%LOCALAPPDATA%\oxring\oxring.ini` from `oxring.ini.example` if missing, and
adds the manifest under
`HKCU\Software\Khronos\OpenXR\1\ApiLayers\Implicit`. Undo with
`scripts\uninstall.ps1`. To bypass without uninstalling, set `enabled=0`, or
set the environment variable `DISABLE_XR_APILAYER_NIR_OXRING=1`.

After a rebuild, run `install.ps1` again to copy the new DLL (DCS must be closed).

## Settings

`%LOCALAPPDATA%\oxring\oxring.ini`, read when the app creates its OpenXR
instance. See [oxring.ini.example](oxring.ini.example).

The ini is also reloaded live: save it while flying and `enabled`, `sharpness`
and `stats_interval_sec` take effect on the next frame (`enabled=0` sends DCS's
low-res image straight to VD, handy for A/B comparison). The other keys change
the swapchain sizes and only apply the next time DCS starts VR; the log says so.
A background thread waits on Windows folder-change notifications, so there is
no polling; the render thread checks one atomic counter per frame. If the
layer started with `enabled=0` it is fully detached and needs a restart.

| Key | Default | Meaning |
| --- | --- | --- |
| `enabled` | `1` | `0` makes the layer a passthrough. |
| `apps` | `DCS` | Comma-separated substrings matched against exe and app name. `*` = all. |
| `render_scale` | `0.6667` | Per-eye render size as a fraction of the runtime's recommendation. |
| `render_width`, `render_height` | `0` | Exact per-eye size. Set just one to keep the runtime's aspect ratio (VD's FOV tangent crop changes it). |
| `output_scale` | `1.0` | Upscaled size as a fraction of the runtime's recommendation. |
| `output_mode` | `runtime` | `runtime`: output is always the runtime's per-eye size (VD preset x FOV tangent), whatever DCS pixel density is. `relative`: DCS pixel density also scales the output. |
| `sharpness` | `0.4` | 0 to 1. Upscale path only. |
| `passthrough_tolerance` | `0.02` | If DCS's image is within this fraction of the output size, submit it untouched (no GPU work). |
| `stats_interval_sec` | `0` | Seconds between stats lines in the log; 0 = off. |

The log is `%LOCALAPPDATA%\oxring\oxring.log`. It records the size VDXR
recommends, the size given to DCS, and every swapchain created.

With `stats_interval_sec` set, it also writes one line per interval:

```
stats 10.0s: per-eye 2048x2144 -> 3072x3216 | 720 frames (72.0 fps), 2.0 views/frame | gpu ms avg/min/max: upscale 0.260/0.256/0.266  sharpen 0.084/0.083/0.085  total 0.352/0.341/0.795 | 720 timed, 0 skipped
```

The resolutions are the per-eye rect DCS actually submitted in the last frame
(so DCS pixel density shows up there) and the rect sent to the runtime. GPU
times come from D3D11 timestamp queries around the two passes, summed over
both eyes, and read back a few frames later so nothing waits on the GPU.
"skipped" counts frames whose results weren't back in time or were unreliable
(disjoint). While stats are on, the layer flushes the context once per frame
so the queries are submitted; with stats off no queries are issued at all.

## Notes for DCS

- DCS's pixel density multiplies whatever oxring recommends. With the default
  `output_mode=runtime` that only changes DCS's render size (and so the amount
  of upscaling); the image sent to VD stays at VD's size. At `render_scale`
  0.6667, PD 1.5 means no upscaling at all.
- Quad views (foveated) is not supported yet; oxring only rescales primary
  stereo and leaves other view configurations alone.

## Status

Version 0.1. Verified with the offline harness only. Not yet run against VDXR or
DCS. Known gaps:

- Depth submitted via `XR_KHR_composition_layer_depth` is passed through at the
  lower resolution, unchanged. Fine if VD ignores depth; untested.
- MSAA swapchains (sample count > 1) are not upscaled.
- No in-headset overlay or hotkeys; resolution settings change on restart.
- Upscaler is a custom bicubic + sharpen. AMD FSR1 (EASU + RCAS) or NVIDIA NIS
  (both MIT) are the obvious next upgrades. DLSS is not practical here because
  DCS doesn't expose motion vectors to a layer.

## Prior art

[OpenXR Toolkit](https://github.com/mbucchia/OpenXR-Toolkit) by Matthieu
Bucchianeri did similar upscaling (NIS, FSR, CAS) and is unmaintained. oxring
borrows the general approach but no code.

## License

MIT, see [LICENSE](LICENSE).
