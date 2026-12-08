# BitXR

**Soft foveated rendering for DCS World in VR.**

BitXR is an OpenXR layer that adds soft foveated rendering to DCS in VR. It
shades the centre of your view in full detail and, moving outward, shades the
scene, the water and screen space ambient occlusion (SSAO, when enabled in DCS)
in progressively larger blocks of pixels using Variable Rate Shading (VRS).
Unlike Quad Views, it never lowers the resolution, so outlines stay sharp
everywhere, and only textures and shading soften toward the periphery. Think of it as MSAA in reverse: MSAA x4
checks edges four times per shaded pixel, while VRS x4 shades once for four
pixels.

BitXR saves 5 to 10% of GPU load, or up to 20% when SSAO is enabled in DCS,
for a flight with fewer stutters, or room for a higher resolution or better
graphics settings.

## What you need

- Windows 10 or 11
- An NVIDIA RTX 20 series card or newer
- DCS World in VR through OpenXR (for example Virtual Desktop with VDXR, or
  Quest Link)

Nothing else to download: no runtimes, no redistributables.

## Install

1. Download `BitXR.exe` from the
   [Releases page](https://github.com/nir/bitxr/releases).
2. Run it. If Windows shows "Windows protected your PC", click **More info**,
   then **Run anyway**.
3. On the **Home** page, click **Install**.
4. Start DCS and fly.

No admin rights are needed. BitXR installs into your user folder and adds
itself to the Start menu, so you can open the settings again any time.

To update, download the new `BitXR.exe`, run it and click **Update**. To
remove BitXR, click **Uninstall** on Home, or use Windows' **Apps &
features**. Close DCS first in both cases.

BitXR used to be called oxring. If you have oxring installed, the app shows
**Update** on Home: it replaces oxring with BitXR and keeps your settings.

## The settings app

**Home** shows whether BitXR is installed and whether DCS is running with it.
While you fly, it shows your per-eye resolution and frame rate. The **Enable the
BitXR OpenXR layer** switch turns the whole layer on or off; DCS picks that up
the next time it starts.

**Geometry** foveates the geometry passes, which draw the 3D world: terrain,
aircraft, clouds and the cockpit. It is also where you shape the foveated area.
The preview shows both eyes:

- **No VRS (full detail area):** the centre, shaded as usual.
- **VRS x2:** a ring around it, shaded at half the rate.
- **VRS x4:** the next ring, shaded at a quarter of the rate.
- **VRS x16 (least work area):** the rest, at the edges of the view you hardly
  see in the headset.

The sliders:

- **Full detail:** size of the full detail area. Larger looks sharper, smaller
  saves more GPU time.
- **VRS x2:** outer edge of the VRS x2 area.
- **VRS x4:** outer edge of the VRS x4 area. Everything beyond it is VRS x16;
  90 turns VRS x16 off.
- **Vertical offset:** moves the areas down or up. Most pilots look slightly
  down at their instruments.
- **Instrument panel distance:** set it to how far away your instrument panel
  is, so the gauges look equally sharp in both eyes.

**Turn on** switches foveation of the geometry passes on and off instantly,
even in flight, which makes it easy to compare. **Show mask in headset**
colours the areas in your headset so you can see them while you tune; turn it
off before you fly. **Reset to defaults** brings back BitXR's defaults.

**SSAO & water** is for SSAO (when enabled in DCS) and water, which DCS draws
as separate passes after the geometry passes, with their own switch.
**Foveate SSAO and water** softens them the same way, with the same
areas: full detail in the centre, VRS x4 out to the edge of the VRS x4 area,
VRS x16 beyond it. **Turn off SSAO** skips SSAO entirely, as if it were off in
DCS, without a restart. **Adaptive** makes foveated SSAO and water one step
coarser while the GPU is nearly maxed out, and the **PERFORMANCE MODE** badge
lights while it does. **Show mask in headset** draws lines where SSAO and water
get coarser.

Every change applies right away, even in flight.

## Tips

- Start with the defaults and fly a familiar mission. Flip **Turn on** off and
  on to compare.
- Spend the GPU time you save: raise the pixel density in DCS a little, or turn
  up a graphics setting.
- If the instruments look blurry in one eye, lower **Instrument panel
  distance**.

## Questions

**Does it lower the resolution?** No. DCS renders at the resolution you set,
and BitXR only changes how often the scene, the water and SSAO are shaded
toward the periphery.

**Does it change DCS files?** No. It's an OpenXR layer that loads alongside
DCS, so it doesn't affect the DCS integrity check.

**Does it work with Quad Views?** No, BitXR works with regular stereo
rendering only.

**AMD or Intel graphics?** Not yet. BitXR uses NVIDIA's VRS.

**Which headsets?** Any headset DCS runs on through OpenXR. BitXR was
developed on a Quest 3 with Virtual Desktop.

## For the curious

All settings live in `%LOCALAPPDATA%\BitXR\bitxr.ini`. The settings app
covers the ones most pilots need; [bitxr.ini.example](bitxr.ini.example)
explains the rest. How BitXR works, how to build it and its diagnostic tools
are in the [technical notes](docs/TECHNICAL.md).

## Fly with us

If you enjoy WWII aviation, come join us on **4AA Project Overlord**, a
historically accurate server that recreates the air war over Normandy in June
and July 1944. [Join our Discord](https://discord.com/invite/4aa). (4AA is not
connected with BitXR; for help with BitXR, open an issue here.)

## Credits

By Nir Aides. Built with Claude, Dear ImGui, MinHook, NVIDIA NVAPI and the
Khronos OpenXR headers. Inspired by
[OpenXR Toolkit](https://github.com/mbucchia/OpenXR-Toolkit) by Matthieu
Bucchianeri, which had foveated rendering through VRS. BitXR is not affiliated
with Eagle Dynamics or NVIDIA.

MIT license, see [LICENSE](LICENSE).
