# Headset data readable without root

What NewLink and the VR Performance Logger can read from standalone headsets without rooting them, by brand.
Status: **verified** means checked on real hardware, **documented** means taken from the vendor's documentation
and not checked yet, **to check** means a lead that still needs a headset.

## Three ways in

1. **The NewLink headset app** (any brand, no adb, no developer mode, no root): the plug-and-play path, and the only
   one users will have. Since app 0.1.1 it reads the standard Android APIs every 2 seconds on a thread of its own
   (`stream/headset/src/telemetry.cpp`): battery level, charging and temperature (the sticky `ACTION_BATTERY_CHANGED`
   broadcast), thermal status (`PowerManager.getCurrentThermalStatus`, Android 10+), Wi-Fi signal, frequency and link
   speeds (`WifiManager.getConnectionInfo`, permission `ACCESS_WIFI_STATE`, no location permission needed). Once a
   second it sends them with its stream statistics (pictures shown, decode time, data received, display margin) to the
   PC app as `nlc::Telemetry` (`stream/src/nl_control.h`). The PC app shows them and leaves them in
   `%LOCALAPPDATA%\VRPerformanceLogger\live\newlink-headset.json`, which the VR Performance Logger records.
2. **adb** (developer mode on, USB or Wi-Fi): for developers and testers only, never required. The `shell` user can
   read `dumpsys battery`, `dumpsys wifi`, `dumpsys thermalservice`, `getprop` and the logcat output of every app.

## By brand

| Data | PICO 4 / 4 Ultra | Meta Quest 2 / 3 / 3S / Pro | VIVE Focus Vision / XR Elite | Galaxy XR (Android XR) |
|---|---|---|---|---|
| Model, Android version (`getprop`) | verified | documented | documented | documented |
| Battery, charging, battery temperature (`dumpsys battery`) | verified | documented (standard Android) | documented (standard Android) | documented (standard Android) |
| Wi-Fi RSSI, link speed, frequency (`dumpsys wifi`) | verified | to check | to check | to check |
| Thermal status and CPU / GPU / skin temperatures (`dumpsys thermalservice`) | verified (Android 10) | to check | to check | to check |
| Runtime frame statistics (logcat) | NewLink app statistics (verified) | `VrApi` line every second: FPS, stale frames, tears, CPU / GPU levels and load, temperature (documented) | `VRMetric` (Wave SDK), `RENDER_ATW: [FPS] new texture` (VIVE OpenXR), `CPU_USAGE` (documented) | no public logcat tag found; Google points to its Performance Metrics API (to check) |
| Controller batteries | to do (OpenXR has no battery API; PICO's own extension to check) | `dumpsys OVRRemoteService` (to check: output format) | to check | to check |
| NewLink app statistics (`NewLink` logcat tag) | verified | same app, to check | same app, to check | same app, to check |

The VR Performance Logger follows the right logcat tags for the brand it finds (`getprop ro.product.manufacturer`):
`NewLink` everywhere, plus `VrApi` on Meta and `VRMetric` / `RENDER_ATW` on HTC. A USB adb id is the
headset's serial number, so the logger only records the model.

## Next steps

- Check the NewLink headset app's values (path 1) on each brand: Android only guarantees the APIs it uses, a
  vendor may still leave some empty (they then stay empty in NewLink and in the logger).
- On each new headset: run `VRPerformanceLogger.exe --selftest`, then a short session with adb connected, and turn the
  "to check" cells into "verified" (or fix the parsers).

## Sources

- Meta, logcat statistics: <https://developers.meta.com/horizon/documentation/native/android/ts-logcat-stats/>
- Meta, OVR Metrics Tool: <https://developers.meta.com/horizon/documentation/unity/ts-ovrmetricstool/>
- VIVE, performance tuning guide: <https://dl.vive.com/SDK/openxr/vive_xr_performance_tunning_guide.pdf>
- Android XR, performance: <https://android-developers.googleblog.com/2025/10/optimizing-performance-for-android-xr.html>
- Windows, adapter performance data: <https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmthk/ns-d3dkmthk-_d3dkmt_adapter_perfdata>
