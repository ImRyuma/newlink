# NewLink: notes for Claude Code

NewLink streams SteamVR from a Windows PC to standalone headsets over Wi-Fi. It has three parts: an Electron PC
app, a SteamVR driver with a built-in streaming server, and a native OpenXR headset app. The project is tested on the
PICO 4 Pro. Meta Quest and HTC VIVE come next, using the same headset APK.

Everything committed here is in English: code, comments, messages, docs and commit messages.

## Map

| Path | What it is |
|---|---|
| `app/` | Electron shell (`electron/`) and the UI (`ui/`) |
| `src/service/` | PC app services: `engine.js` (installs the driver, SteamVR settings), `headset-control.js` (control channel with the headset), `headset-pairing.js`, `steamvr.js`, `vrcft.js`, `logger.js` |
| `src/device/models.js` | Headset models recognized from the OpenXR runtime name, with their capabilities |
| `src/config/` | `profiles.js` (per-headset settings), `resolutions.js`, `store.js` |
| `stream/src/` | Shared C++: `nl_protocol.h` (stream protocol), `nl_control.h` (control channel), `nl_auth.h` (pairing), Media Foundation encoder, audio |
| `stream/driver/` | `driver_newlink.dll`: `driver.cpp` (devices), `server.cpp` (stream server), `resources/` (input profiles, render models) |
| `stream/headset/` | Headset app (C++, OpenXR, GLES 3, Android). `src/main.cpp` holds the OpenXR session and frame loop; `src/xr_vendor.cpp` lists the vendor extensions and controller profiles |
| `stream/desktop/` | `newlink_desktop.exe`, the desktop mode |
| `stream/receiver/` | `newlink_receiver.exe`: PC to PC. Shows the stream on a second PC's headset through its OpenXR runtime; acts as a NewLink headset to the sending PC (`stream/receiver/README.md`) |
| `stream/tools/` | Test programs (`nl_test.cpp` streams a test picture) and `convert_webxr_controllers.py` |
| `vrcft/` | VRCFaceTracking module |
| `tests/` | Node tests for `src/` |
| `tools/vrpl.json` | The VR Performance Logger release bundled in `logger/` next to `NewLink.exe` (its own repository, ImRyuma/VRPL) |
| `experimental/` | Prototypes, not shipped |

Adding a headset (Quest, VIVE...): `docs/adding-a-headset.md`. Design and roadmap: `stream/DESIGN.md`. Driver settings: `stream/README.md`. Headset app: `stream/headset/README.md`.

## Commands

```
powershell -ExecutionPolicy Bypass -File stream/build.ps1 -Targets driver,newlink_desktop
powershell -ExecutionPolicy Bypass -File stream/build.ps1 -Targets newlink_receiver,receiver_test   # then build\stream\receiver_test.exe
powershell -ExecutionPolicy Bypass -File stream/headset/build.ps1 [-Install -Device <adb device>]
powershell -ExecutionPolicy Bypass -File tools/build-app.ps1 -ElectronZip <zip> -Sha256 <hash>
powershell -ExecutionPolicy Bypass -File tools/package.ps1   # installer (Inno Setup 6) and portable zip in dist/
node tests/run.js
```

Without Node.js, run the tests with NewLink's own runtime: set `ELECTRON_RUN_AS_NODE=1`, then run
`build\NewLink\NewLink.exe tests\run.js`.

Outputs: driver in `build/stream/newlink`, APK in `build/stream/headset/NewLink.apk`, app in `build/NewLink/`.

Logs:
- headset: `powershell -File tools/headset-log.ps1 [-Setup|-Errors|-Follow] [-Device <ip>:5555]` (filters the
  NewLink tag; never dump the full logcat)
- driver: SteamVR's `vrserver.txt`, lines prefixed `[NewLink]`

## Rules

- **One headset APK for every brand.** Use standard OpenXR first. Use vendor extensions (PICO/BD, `XR_FB_*`,
  `XR_META_*`, `XR_HTC_*`) only when the runtime lists them, with a fallback (the `kFeat*` capability bits, set in
  `src/xr_vendor.cpp`). Resolve vendor functions with `xrGetInstanceProcAddr`. Never link, ship or copy vendor SDK binaries,
  headers or models. Manifest entries for one vendor must be harmless on the others.
- **Plug and play for users.** No feature may need adb, root, developer mode or sideloading. adb is for development
  diagnostics only.
- **No PICO Connect dependency.** NewLink's own driver and headset app replace it. NewLink no longer turns
  `driver_pico` off (older versions did; `engine.js` puts the user's value back).
- **Stay out of other SteamVR setups.** The driver only takes the headset in a SteamVR that is NewLink's
  (`driver.cpp` `ShouldActivate`); its settings live in `%LOCALAPPDATA%\NewLink`, not in `steamvr.vrsettings`.
- **Controller models** come from WebXR Input Profiles (MIT, keep the notice), converted by
  `stream/tools/convert_webxr_controllers.py`.
- **Deploying the driver:** the app reinstalls the driver from its bundled copy
  (`build/NewLink/resources/app/steamvr/newlink`) at every start, so update the bundle too, not only `%LOCALAPPDATA%`.
- **Unknown headsets** keep every option available instead of hiding features (`models.js`).
- **VR Performance Logger (VRPL)** lives in its own repository (ImRyuma/VRPL, local checkout `../VRPL`). NewLink
  bundles the release pinned in `tools/vrpl.json` (version + SHA-256 of the portable zip); `build-app.ps1` downloads it
  from the GitHub release and sets `streamer = newlink`, `managed_by = NewLink`, `adb_wifi = false`. Logger changes go to VRPL: release
  it, then bump `tools/vrpl.json` here. The files NewLink writes for it (`driver-live.json`,
  `live\newlink-headset.json`, `settings.ini`, see `src/service/logger.js` and `stream/driver/server.cpp`) are read by
  VRPL's `src/Streamers/NewLink*.cs`: change their format in both repositories together. `-VrplDir ../VRPL` bundles a
  development build to test both sides before a release.

## Saving context

- `stream/headset/src/main.cpp` (about 2,300 lines) and `stream/driver/server.cpp` (about 1,500 lines) are large.
  Grep for the function you need and read that range, not the whole file.
- `stream/driver/resources/rendermodels/` is generated mesh data. Do not read it.
- `private/`, `build/`, `dist/` and untracked root folders are local material. Ignore them unless asked.
