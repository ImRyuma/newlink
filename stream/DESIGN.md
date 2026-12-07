# NewLink streaming engine: design notes

Goal: stream SteamVR to standalone headsets with NewLink's own components only (a SteamVR driver on the PC, NewLink's
app on the headset), with image quality and latency at least as good as the headset makers' own streaming apps.

## How the existing streamers work

| | PICO Connect 10.6 | ALVR (open source) | Virtual Desktop (commercial) | Steam Link / VRLink (Valve) |
|---|---|---|---|---|
| PC entry point | SteamVR driver (direct mode) + separate service (`ps_server.exe`) over local TCP | SteamVR driver that hosts the whole server (Rust) | own OpenXR runtime (VDXR) or SteamVR driver | built into SteamVR |
| Headset side | stock system app (decoder, super-resolution, sharpening, reprojection, tracking) | sideloaded OpenXR app | store app | store app (Quest) |
| Encoder | NVENC / AMF / Intel MFT, H.264 / HEVC / AV1, one stream per eye | NVENC / AMF / QSV / VAAPI (FFmpeg or native), H.264 / HEVC / AV1, both eyes in one picture | NVENC / AMF, H.264(+), HEVC (10-bit), AV1 | H.264 / HEVC |
| Transport | one TCP connection, plain protobuf + Annex-B | UDP (or TCP), packets split in shards, adaptive bitrate | UDP, proprietary | UDP |
| Edge compression | "AADT": render 2208 px per eye, edges compressed to 1472 px before encoding | foveated encoding (warp before encoding, unwarp on the headset) | foveated / sliced encoding | foveated streaming on supported headsets |
| Reprojection | headset (pose sent with each frame) | headset (OpenXR timewarp with the frame's pose) | headset, plus frame synthesis (SSW) | headset |

Common ground of the good streamers:

1. **Zero copy on the PC**: the compositor's eye textures are converted to NV12 and encoded on the GPU, never read back.
2. **Low-latency encoder settings**: no B-frames, no look-ahead, CBR or capped VBR, infrequent key frames, intra
   refresh or slices instead of big key frames, encoder sessions per eye or one wide picture.
3. **The pose travels with the frame**: the headset reprojects with the exact pose the game rendered with.
4. **Pacing**: frames are encoded as soon as SteamVR presents them, vsync events come from the driver.
5. **Fewer pixels where the eye does not look**: edge compression / foveated encoding.

## NewLink's choice: own PC server + own headset app

- Both ends are NewLink's, so one OpenXR app can run on every headset (vendor extensions optional) and the protocol
  (`src/nl_protocol.h`) can do what a vendor's app cannot: edge compression and the foveated encoder with NewLink's
  own unwarp, eye-tracked foveation, adaptive bitrate decided from the headset's acknowledgements, pairing with a code.
- Cost: the headset app has to do the decoder, the colour and the reprojection itself (OpenXR does the reprojection
  from the pose sent with each frame) and to ask the runtime for hands, eyes, face and body.

```
SteamVR vrserver.exe
  └─ driver_newlink.dll (stream/driver)
       ├─ HMD, direct mode: CreateSwapTextureSet / SubmitLayer / Present
       ├─ copy of each eye (GPU) → sharpening, edge compression → D3D11 video processor → NV12
       ├─ hardware encoder per eye (Media Foundation: NVENC / AMF / Quick Sync), in parallel
       ├─ NewLinkLink (stream/src): discovery, TCP stream (video, audio, tracking, haptics)
       └─ controllers (one pair per headset family), hands, body trackers, haptics
```

Changing headsets without restarting SteamVR (`Family` in `driver/driver.cpp`): the driver picks a headset family
(PICO, Quest) from the model the headset app reports. SteamVR has one headset device for the whole session, so that
device takes the new headset's name, icons, IPD and field of view (`SetDisplayProjectionRaw`). Each family has its own
pair of controllers: NewLink's PICO models and profile, or the Touch render models and input profile that ship with
SteamVR's Oculus driver. The pair of the headset that left is shown disconnected (SteamVR cannot remove a device), the
new one is added the first time. The last model is kept in `driver_newlink.headsetModel`, so SteamVR starts with its
devices. Not followed yet: the render size (`eyeSize`), set when SteamVR starts. Test without a second headset:
`adb shell setprop debug.newlink.model "Quest 3"`, then restart the headset app (empty value to undo).

## Settings that matter (and where they live)

| Setting | Where | Notes |
|---|---|---|
| Refresh rate | headset: 72 or 90 Hz (display modes); NewLink `refreshRate` | the headset app reports its rates |
| Field of view | headset app, from the OpenXR views (±0.907 rad per eye on PICO 4) | passed to SteamVR's projection |
| IPD | headset app, from the OpenXR views | |
| Decoder | Snapdragon XR2: HEVC and H.264 up to 8192 px, no AV1 decoder on PICO 4 | HEVC is the default |
| Resolution per eye | NewLink `eyeSize` (render), `encodeSize` (encoded) | NewLink headset app: below `eyeSize`, edges compressed (`warpCenterPercent`, `warpEdgePercent`, see `EdgeWarp` in nl_protocol.h) and expanded by the headset's shader |
| Bitrate per eye | NewLink `bitrateKbps` | CBR |
| Sharpening, colour | sharpening on the PC before encoding (`sharpenPercent`), colour in the headset app's shader | |
| Foveation level | `persist.pvr.foveation.level` on the headset | headset rendering, not the stream |

## Roadmap

1. Done: overlay layers, PC sound and headset microphone, controllers with models, hand tracking, face and body
   tracking, desktop mode, adaptive bitrate, edge compression and the foveated encoder (PICO 4 Pro eye tracking).
2. Other headsets with the same app: Meta Quest, VIVE (standard OpenXR, vendor extensions optional).
3. Native NVENC / AMF paths (lower latency than Media Foundation, slices, intra refresh), AV1 where the headset
   decodes it, and per-region quality (a QP map) as an alternative to the foveated warp.
4. PC to PC (`receiver/`): a second PC with its own headset and SteamVR shows the stream through its OpenXR
   runtime, acting as a NewLink headset to the sending PC. First version: video, audio, head and controllers.
5. UDP transport with loss recovery. (Pairing with a code: done; the stream stays unencrypted on the local network.)
