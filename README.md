# BitXR

**Soft foveated rendering for DCS World on Meta Quest 3 and other headsets without eye tracking.**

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

&nbsp;

<p float="left" align="center">
    <a href="https://github.com/user-attachments/assets/0572e43c-21f5-4454-9c76-4d6920f81364"><img alt="Spitfire over Normandy, without foveated rendering: 59 fps" width="400" src="https://github.com/user-attachments/assets/0572e43c-21f5-4454-9c76-4d6920f81364" /></a>
    <a href="https://github.com/user-attachments/assets/36285b4a-3163-4a80-9546-423df0ecbb38"><img alt="Spitfire over Normandy, with foveated rendering: 72 fps" width="400" src="https://github.com/user-attachments/assets/36285b4a-3163-4a80-9546-423df0ecbb38" /></a>
    <br>
    <sub>Same view on a 72 Hz headset. Without foveated rendering (left): 59 fps. With foveated rendering (right): a full 72 fps. Click to zoom.</sub>
</p>

## Eye tracking

With a headset that tracks your eyes, the full detail area can follow where you
look instead of sitting in one place. That lets it be smaller, which saves
more GPU time, and you no longer see the coarser shading when you glance
sideways. DCS still renders two views (no Quad Views); BitXR only moves the
foveation rings.

It is off by default. Switch it on on the **Eye tracking** page, then start
DCS. It needs a headset and runtime that offer the OpenXR extension
`XR_EXT_eye_gaze_interaction`, for example a Steam Frame over Steam Link: turn on
eye tracking in the headset, and in Steam Link's settings the sharing of eye
tracking data with other apps on the PC. The page says whether the rings follow
your eyes, and if not, why.

It costs DCS's render thread a little CPU time whenever the rings move: 0.14 ms
with geometry foveated, 0.29 ms with SSAO and water too, measured on GitHub's
build machine, at most every second frame unless your eyes jump. Asking the
runtime for the gaze and the upload to the graphics card come on top. If the CPU
limits your frame rate, expect a sharper picture where you look rather than more
frames. Switched off, your gaze isn't read.

## What you need

- Windows 10 or 11
- An NVIDIA RTX 20 series card or newer
- DCS World in VR through OpenXR (for example Virtual Desktop with VDXR, or
  Quest Link)
- Any anti-aliasing setting in DCS (MSAA, DLAA or none). Upscaling such as DLSS
  needs BitXR 0.6.0 or newer; with older versions, turn it off

Nothing else to download: no runtimes, no redistributables.

## Install

[![VirusTotal: clean](https://img.shields.io/badge/VirusTotal-clean-brightgreen)](https://www.virustotal.com/gui/file/3c0b6fb99cb665ba26ab2a67946214b94c53bb3fea66caf0b32eb94ee70d31b1)

1. Download `BitXR-0.8.0.msi` from the
   [Releases page](https://github.com/nir/bitxr/releases).
2. Run it and click **Install**. If Windows shows "Windows protected your PC",
   click **More info**, then **Run anyway**.
3. Start DCS and fly.

BitXR installs for all users, so Windows asks for administrator permission. It
adds itself to the Start menu, so you can open the settings again any time.

To update, close DCS and BitXR, then run the newer MSI. If your version is older
than 0.7.5, uninstall it first. Your settings are kept. To remove BitXR, close
DCS and use **Apps > Installed apps** in Windows Settings.

## The settings app

BitXR works out of the box with its defaults. The BitXR app in the Start menu
lets you turn the layer on or off, resize the full detail area, soften SSAO and
water, and trim the field of view to what you can see through your lenses. Most
changes apply right away, even in flight. Each setting explains itself in the
app.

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

**Does it use eye tracking?** Yes, if you switch it on and the headset and runtime
offer it (see [Eye tracking](#eye-tracking)). It still renders two views, so it
doesn't add the CPU load of Quad Views.

**AMD or Intel graphics?** Not yet. BitXR uses NVIDIA's VRS.

**Which headsets?** Any headset DCS runs on through OpenXR. BitXR was
developed on a Quest 3 with Virtual Desktop.

## For the curious

All settings live in `%LOCALAPPDATA%\BitXR\bitxr.ini`, and those of
push-to-talk in `push-to-talk.ini` next to it. The settings app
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
Khronos OpenXR headers. Foveated rendering with VRS was previously done for DCS
by [OpenXR Toolkit](https://github.com/mbucchia/OpenXR-Toolkit) by Matthieu
Bucchianeri. BitXR is not affiliated with Eagle Dynamics or NVIDIA.

MIT license, see [LICENSE](LICENSE).
