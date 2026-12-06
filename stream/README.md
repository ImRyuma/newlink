# NewLink streaming engine

NewLink's PC side for PC VR streaming: a SteamVR driver with a built-in streaming server that talks to NewLink's
headset app ([headset/](headset/README.md)). No other streaming software is used on the PC.

- `src/` — `newlink_link` and `nl_protocol.h` (the stream protocol with the headset app), `nl_control.h` (the
  control channel the NewLink PC app speaks), `encoder_mf` (hardware encoder through Media Foundation and NV12
  conversion with the D3D11 video processor), `audio` (PC sound capture and microphone playback).
- `driver/` — the SteamVR driver `driver_newlink.dll` (HMD in direct mode, controllers, hands, body trackers,
  haptics) and its server.
- `desktop/` — `newlink_desktop.exe`, the desktop mode (the PC screen in the headset).
- `headset/` — the NewLink headset app (OpenXR, Android).
- `tools/` — test programs (`nl_test.cpp` streams a test picture to the headset app, `audio_test.cpp` lists the
  outputs and checks the audio capture, `warp_test.cpp`, `rate_test.cpp`, `calib_test.cpp`...) and `convert_webxr_controllers.py`.
- [DESIGN.md](DESIGN.md) — comparison with other streamers, choices and roadmap.

## Build

Visual Studio 2022 (or Build Tools) with the C++ x64 tools and a Windows SDK:

```
powershell -ExecutionPolicy Bypass -File stream/build.ps1 -Targets driver,newlink_desktop
```

The driver is written to `build/stream/newlink`.

## Use

The NewLink app installs the driver in SteamVR (while SteamVR is closed) and writes its settings to
`%LOCALAPPDATA%\NewLink\driver-settings.txt` at any time (Settings > Streaming, Video, Audio and Tracking); the next
SteamVR start reads them.

The driver only takes the headset in a SteamVR that is NewLink's: one the NewLink app started (`forcedDriver` below), or
one started by hand while the NewLink app has a headset connected (`session.txt`, refreshed by the app every few
seconds). In any other SteamVR (Index, VIVE, Quest Link, Virtual Desktop, Steam Link...) it adds no device and starts
nothing, and logs why. It writes `driver-status.txt` (`active`, vrserver's `pid`) so the app knows; asked to start
SteamVR from the headset while such a SteamVR runs, the app restarts it as NewLink's. For development, set
`alwaysActivate` to 1 to skip that check.

By hand:

1. Register the driver: `"<SteamVR>\bin\win64\vrpathreg.exe" adddriver <repo>\build\stream\newlink`.
2. If other HMD drivers are installed, turn them off in SteamVR > Settings > Startup / Shutdown > Manage Add-ons, or
   set `"steamvr": {"forcedDriver": "newlink"}` in `steamvr.vrsettings`. The NewLink app sets it only for the starts
   it makes itself, and the driver puts the previous value back as soon as it loads. To use another streaming app,
   turn NewLink off in the same add-ons list: the app leaves it off and warns about it.
3. Pair the headset once with the NewLink app (code shown in the headset). The driver reads the keys from
   `%APPDATA%\NewLink\pairing.txt` and connects only to paired headsets (`src/nl_auth.h`).
4. Start the NewLink headset app, then SteamVR. The driver connects to the headset at the address the NewLink app
   knows (`session.txt`), so Windows Firewall needs no rule; without the app it listens for the headset's announcement
   on UDP 9948, which a firewall may block (a network marked Public), and connects to TCP 9947 (9943 for headset apps
   from before the port change).

Settings, as `key=value` lines in `driver-settings.txt`, or in the `driver_newlink` section of `steamvr.vrsettings`
(read when the file lacks a key; the app removes the stream settings older versions wrote there): `frameSync` (1 locks the SteamVR vsync to the headset's frames, 0 keeps a steady
PC clock), `headsetHost` (empty: discovery), `eyeSize` (pixels per eye), `encodeSize` (encoded size per eye; below
`eyeSize`, the edges are compressed and expanded back by the headset), `warpEdgePercent` (with edge compression, the
sharpness left at the picture's borders, percent of the sharp zone's; the zone is sized to stay 1:1 and the quality
falls linearly towards the borders; set from the app's presets and advanced settings), `foveaGaze` (with edge compression, the sharp
zone follows the eyes), `refreshRate`, `bitrateKbps` (per eye), `adaptiveBitrate` (1, default: the bitrate follows
what the network carries, up to `bitrateKbps`, from how much of the stream the headset has not acknowledged yet before
each frame; 0: fixed; changed live), `codec` (`hevc` or `h264`), `gpuPriority`
(GPU scheduling priority of the driver's own passes, -7 to 7, default 7: ahead of the game's work; 0 leaves Windows'
default), `encoderMinQp` (lowest encoder quantizer, default 10, 0: the encoder's own; keeps still pictures from
getting frames the headset is slow to decode), `encoderApi` (`auto`, default: NVIDIA's own encoder API, NVENC, on
NVIDIA GPUs and Media Foundation on the others; `nvenc`; `d3d12`, Direct3D 12 video encoding, HEVC only; `mf`; any of them
falls back to Media Foundation when it cannot start), `encoderZoneQp` and `encoderEdgeQp` (NVENC and D3D12, HEVC: quantizer
offsets of the sharp zone, default -4, and of the picture's borders, default 6, with a linear ramp over a quarter of
the picture between them; the zone is the edge compression's 1:1 centre, which follows the eyes, else the middle of
the picture; both 0: the same quality everywhere), `encoderPreset` (NVENC preset, 1 to 7, default 1, the fastest), `fovMarginPercent` (rendered field of view widened by this percent on each edge so fast head turns show no black edges, 0 to 20, default 0: each percent costs about a percent of sharpness), `sharpenPercent` (sharpening on the PC before encoding, 0 to 100; above 0 the headset's own sharpening turns off; at 0 the headset sharpens at full strength, except on PICO headsets, whose compositor super resolution the headset app keeps on unless it is turned off: there the PC sharpens at the strength of the headset menu, full by default), `superResolution` (PICO headsets: the compositor super resolution of the video, `ngsr` (default), `gsr` or `off`, applied at once), `colorMode`, `saturationPercent`,
`audioDevice` (PC sound sent to the headset: empty for automatic, i.e. every hardware output a program plays on, which
is a software mixer's final mix, else the default output; `off`; or output names, or parts of them, separated by `|`
and mixed together; changed live through `audioSource` in stream-live.txt), `micDevice` (output device that plays the
headset microphone: empty finds VB-Audio Virtual Cable or Virtual Audio Cable by itself, `off`, or part of a device
name), `micNoiseSuppression` (1 uses the headset's noise suppressor, 0 turns it off; the headset cancels the echo of
its speakers either way), `handTracking`, `faceTracking`, `bodyTrackers`, `alwaysActivate`.

The driver also checks that the encoder makes the bitrate it is given (`driver/bitrate_calibration.h`): an encoder
that makes clearly more, over two 2 s windows in a row (AMD's HEVC encoder on a Radeon 610M made three times more), is
then given the bitrate divided by what it overshoots. `vrserver.txt` logs it (`encoder: left eye makes 3.0x the bitrate
it is given`) and the 10 s video line shows what the encoder is given.

The driver keeps the last headset's model and field of view in `driver-state.txt` (moved there from
`steamvr.vrsettings` the first time it saves them).

Debug: create `%TEMP%\newlink-snapshot.request` while streaming; the driver writes the left eye image to
`%TEMP%\newlink-snapshot.bmp`. The driver logs to SteamVR's `vrserver.txt` with the `[NewLink]` prefix.
