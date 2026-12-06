<p align="center">
  <img src="assets/icon-256.png" alt="NewLink logo" width="128" height="128">
</p>

<h1 align="center">NewLink</h1>

<p align="center">
  <b>Stream your SteamVR games from a Windows PC to a standalone headset over Wi-Fi.</b><br>
  Its own SteamVR driver, its own streaming server, its own headset app. Free and open source.
</p>

<p align="center">
  <img alt="Status: coming soon" src="https://img.shields.io/badge/status-coming%20soon-8b5cf6">
  <img alt="PC: Windows 10 and 11" src="https://img.shields.io/badge/PC-Windows%2010%20%7C%2011-3b82f6">
  <img alt="Headsets: PICO and Meta Quest" src="https://img.shields.io/badge/headsets-PICO%20%7C%20Meta%20Quest-14b8a6">
  <img alt="License: GPL-3.0" src="https://img.shields.io/badge/license-GPL--3.0-64748b">
  <img alt="100% vibe coded with AI" src="https://img.shields.io/badge/100%25-vibe%20coded%20with%20AI-f97316">
</p>

> [!NOTE]
> **NewLink is coming soon.** There is no download yet. The first public release will be published here once it is
> polished enough for everyday play. Until then, this page shows what NewLink does and what is being worked on.

> [!TIP]
> **100% vibe coded.** Every line of NewLink, from the SteamVR driver to the headset app and this page, was written
> with AI ([Claude Code](https://claude.com/claude-code) by Anthropic). [ImRyuma](https://github.com/ImRyuma) directs
> the project, decides what it should do and tests every build on real headsets.

<p align="center">
  <img src="docs/images/home.png" alt="NewLink home screen with a connected PICO 4 Pro, live statistics and streaming presets" width="880">
</p>

## Why NewLink

- **Everything in one app.** No other streaming software on the PC, no account. NewLink installs its own SteamVR
  driver and talks to its own headset app.
- **Plug and play.** Install NewLink on the PC and the NewLink app on the headset, type the 6-digit code shown in the
  headset once, and play. No developer mode, no cable, no command line.
- **A sharp picture.** HEVC or H.264 up to 300 Mb/s with an adaptive bitrate, sharpening before encoding, and
  **foveated encoding**: full detail where you look, lighter edges. On headsets with eye tracking, the sharp zone
  follows your eyes.
- **Tuned for each headset.** Every headset model gets its own presets and remembers its own settings. Options a
  headset cannot use are left out.
- **Made to find problems.** A built-in performance analysis tells you which resolution your PC can carry, and the
  VR Performance Logger records each session to explain a stutter or a crash afterwards.

## A look at the app

<table>
  <tr>
    <td width="50%"><img src="docs/images/streaming.png" alt="Streaming settings: resolution, bitrate, adaptive bitrate and codec"></td>
    <td width="50%"><img src="docs/images/tracking.png" alt="Tracking settings: face tracking, VRCFaceTracking module and full body trackers"></td>
  </tr>
  <tr>
    <td align="center"><b>Streaming</b>: resolution, bitrate and codec, with a warning when a setting is too heavy for your PC</td>
    <td align="center"><b>Tracking</b>: face and eye tracking for VRCFaceTracking, hands, and full body trackers</td>
  </tr>
  <tr>
    <td width="50%"><img src="docs/images/home-quest.png" alt="Home screen with a Meta Quest 3 and its own streaming presets"></td>
    <td width="50%"><img src="docs/images/logger.png" alt="VR Performance Logger page with recorded sessions"></td>
  </tr>
  <tr>
    <td align="center"><b>Per-headset presets</b>: a Meta Quest 3 gets presets made for its panels and its chip</td>
    <td align="center"><b>VR Performance Logger</b>: every session recorded, with a time-chart viewer</td>
  </tr>
</table>

<p align="center">
  <img src="docs/images/home-dark.png" alt="NewLink home screen in the dark theme" width="880"><br>
  <sub>Several themes, including a dark one, and 10 languages.</sub>
</p>

## Features

**Streaming**
- HEVC or H.264, up to 300 Mb/s, with an adaptive bitrate that follows the Wi-Fi link.
- Foveated encoding (following your eyes on headsets with eye tracking) or edge compression around a sharp centre.
- Sharpening on the PC before encoding, colour modes, and the headset's own quality filters when it has them.
- Desktop mode: your PC screen in the headset, with the mouse following the pointer.

**Tracking**
- Face and eye tracking sent to VRCFaceTracking through NewLink's own module.
- Hand tracking with fingers when the controllers are put down.
- PICO Motion Tracker body points as SteamVR trackers.

**Sound**
- The PC sound in the headset (all outputs, or only the ones you pick).
- The headset microphone in Windows, through a free virtual audio cable that NewLink finds by itself.

**Ease of use**
- One profile per headset, with presets made for each model.
- Performance analysis of your PC: which resolutions and frame rates it can encode in time.
- PC diagnostics at a glance: graphics card, Windows, SteamVR and network.
- SteamVR can be started from the headset.
- A getting-started guide, several themes, and 10 languages: English, French, German, Spanish, Italian, Brazilian
  Portuguese, Russian, Japanese, Korean and Simplified Chinese.

## Headsets

NewLink uses one headset app for every brand, built on standard OpenXR. Vendor features are used only when the
headset offers them.

| Headset | Status |
|---|---|
| PICO 4 Pro | Main test headset: streaming, face and eye tracking, body trackers |
| PICO 4, PICO 4 Ultra, PICO Neo 3 | Expected to work with the same app |
| Meta Quest Pro | In testing, with eye-tracked foveated encoding |
| Meta Quest 2, Quest 3, Quest 3S | Presets ready, testing next |
| HTC VIVE (Focus Vision, XR Elite) | Planned |

## Roadmap

**Being worked on now**
- Testing on Meta Quest headsets, starting with the Quest Pro.
- Sharper text and fewer artefacts in dark scenes.
- A cleaner microphone level on every headset.

**Before the first release**
- A signed Windows installer.
- The headset app in the headset stores (Meta, then PICO and VIVEPORT), so that no sideloading is needed.

**Later**
- HTC VIVE headsets.
- 10-bit HEVC and AV1 for smoother gradients.

## Requirements

- Windows 10 or 11, with a graphics card that has hardware video encoding (tested on NVIDIA GeForce RTX).
- SteamVR.
- A 5 GHz or 6 GHz Wi-Fi network, with the PC wired to the router.

## Building from source

The source is here for anyone who wants to read or build it. Day-to-day use will only need the release.

1. Download `electron-v33.2.0-win32-x64.zip` and `SHASUMS256.txt` from the
   [Electron v33.2.0 release](https://github.com/electron/electron/releases/tag/v33.2.0).
2. Build the SteamVR driver (MSVC x64 build tools):
   `powershell -ExecutionPolicy Bypass -File stream/build.ps1 -Targets driver,newlink_desktop`
3. Build the app:
   `powershell -ExecutionPolicy Bypass -File tools/build-app.ps1 -ElectronZip <zip> -Sha256 <hash from SHASUMS256.txt>`
4. Run `build\NewLink\NewLink.exe`.

The headset app builds with `stream/headset/build.ps1` ([stream/headset/README.md](stream/headset/README.md)). More
details: [stream/README.md](stream/README.md) for the driver and stream settings, [stream/DESIGN.md](stream/DESIGN.md)
for the design, and [docs/adding-a-headset.md](docs/adding-a-headset.md) to add a headset. Tests:
`powershell -File tools/run-tests.ps1`.

The VR Performance Logger lives in its own repository, [ImRyuma/VRPL](https://github.com/ImRyuma/VRPL).

## Made with AI

NewLink is a 100% vibe-coded project: the code, the tests and the documentation were written by an AI coding agent,
[Claude Code](https://claude.com/claude-code), from ImRyuma's ideas, feedback and tests on real headsets. Claude is
listed as a contributor for that reason. Bug reports and feedback from players are what steer the next changes.

## Privacy

NewLink collects nothing. The only request it makes on the internet is the update check against this repository's
releases. The stream, the control channel and the face data stay on your local network and your PC. Only paired
headsets get the PC's picture, and only paired PCs get the headset's tracking and microphone.

## Use at your own risk

NewLink changes SteamVR's settings (its driver becomes the headset driver while you use it) and can stream beyond the
usual limits, for example at high bitrates. It is provided as is, without any warranty (see the GPL-3.0 licence,
sections 15 and 16). Uninstalling NewLink puts SteamVR's settings back.

## Licence

NewLink is free software under the [GNU General Public License v3.0 or later](LICENSE).

`third_party/openvr/openvr_driver.h` is Valve's OpenVR header, under its own BSD 3-clause licence
([third_party/openvr/LICENSE](third_party/openvr/LICENSE)). The controller models come from the WebXR Input Profiles
(MIT, see `stream/driver/resources/rendermodels/`). `third_party/nvenc/nvEncodeAPI.h` is NVIDIA's NVENC API header
(MIT, notice at the top of the file); the encoder itself comes with the NVIDIA display driver.

## Trademarks

NewLink is an independent project. It is not affiliated with, endorsed by or supported by PICO, ByteDance, Meta, HTC
or Valve, and it does not include or redistribute their software. PICO, Meta Quest, VIVE and SteamVR are trademarks
of their respective owners, used here only to describe compatibility.
