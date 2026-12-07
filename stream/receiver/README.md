# NewLink receiver (PC to PC)

`newlink_receiver.exe` shows a NewLink stream on a second PC's own VR headset. The **sending PC** runs the game in
SteamVR with NewLink's driver, as it does for a standalone headset. The **receiving PC** has the headset (Index, VIVE,
WMR, Quest over Link...) and runs its own SteamVR, or any other PC OpenXR runtime.

```
sending PC                                          receiving PC
SteamVR + driver_newlink  ── video, audio ──▶  newlink_receiver (OpenXR app) ──▶ its SteamVR ──▶ headset
  (stream/driver)         ◀─ head, controllers ─  poses from its OpenXR runtime
```

## How it works

To the sending PC, the receiver is one more NewLink headset. It speaks the headset app's two protocols, so the
driver, the NewLink app, pairing, adaptive bitrate, edge compression and the foveated encoder work unchanged:

- control channel (`src/nl_control.h`, `control.cpp`): hears the NewLink app's announcements, asks the chosen PC to
  connect, pairs with a 6-digit code (printed in the receiver's console, typed in NewLink on the sending PC), then
  asks it to start SteamVR;
- stream (`src/nl_protocol.h`, `net.cpp`): announces itself, accepts the driver's connection after the pairing check
  (`src/nl_auth.h`), sends `HeadsetInfo`, `Tracking` (every frame), `Stats` and `Pong`, and gets the video, audio and
  haptics.

On the receiving side it is a plain OpenXR application (Direct3D 11):

- head and controllers are read in stage space at the predicted display time, the head ahead of it by the measured
  latency (as the headset app does). Controllers: bindings for Touch, Index, VIVE wands, WMR and the simple controller,
  mapped to the protocol's Touch-like layout (Index: a firm press on the left trackpad is the menu button; VIVE and
  WMR: the left menu button is the menu, the right one B);
- each eye is decoded by a Media Foundation hardware decoder (`decoder.cpp`: H.264, or HEVC, 8 or 10-bit, with
  Microsoft's HEVC Video Extensions) on the OpenXR session's own GPU, and drawn by `video_shader.h`, which undoes the
  edge compression and converts BT.709 to RGB;
- the picture goes to the runtime as a projection layer **with the pose it was rendered for** and the field of view
  the PC rendered (`StreamConfig.fov`). The receiving runtime reprojects it to the head's latest pose, the same way as
  for a local game;
- PC sound plays on the receiving PC's default output (`--audio` picks another one).

Not done yet: the microphone, colour modes and sharpening of the headset app, hand, face, body and eye tracking, and
starting the receiver from the NewLink app.

## Use

1. On the sending PC: start NewLink (it listens for headsets).
2. On the receiving PC: start SteamVR with the headset, then `newlink_receiver.exe`. It uses the PC's active OpenXR
   runtime: to go through SteamVR, set it in SteamVR's settings (OpenXR > Set SteamVR as OpenXR runtime). Allow it through the Windows
   firewall when asked: the sending PC connects to it, on TCP 9945 and 9947.
3. Pick the sending PC's number in the console (or `--pc <part of its name>`), type the pairing code it prints in
   NewLink on the sending PC. The receiver then asks that PC to start SteamVR. Next time it reconnects to the last
   PC by itself.

```
newlink_receiver.exe [--pc <name>] [--name <name shown on the sending PC>] [--audio <output device> | off] [--no-launch]
```

Console commands: a PC's number, `list`, `steamvr`, `quit`. The log records the OpenXR session's states and, when
the frame loop stops for more than 3 s, the step it stopped in. Data and log: `%LOCALAPPDATA%\NewLink\Receiver`
(`receiver_id`, `paired_pcs`, `last_pc`, `receiver.log`).

The sending PC shows the receiver under its OpenXR system name (`SteamVR/OpenXR : lighthouse` for an Index, for
example), so the driver gives it the PICO controller family, or the Quest family for an `oculus` system. Pick H.264
in NewLink's video settings if the receiving PC has no HEVC decoder (the receiver says so at start).

## Build and test

```
powershell -ExecutionPolicy Bypass -File stream/build.ps1 -Targets newlink_receiver,receiver_test
build\stream\receiver_test.exe [--size 2208]
```

The build downloads the Khronos OpenXR loader for Windows once (pinned version and SHA-256 in `stream/build.ps1`,
Apache 2.0), and puts `openxr_loader.dll` and its licence next to the exe. `receiver_test` needs no headset: it
checks the stream and pairing over loopback against the driver's `NewLinkLink`, decodes pictures from NewLink's
encoder, and checks the shader's colours and edge expansion.
