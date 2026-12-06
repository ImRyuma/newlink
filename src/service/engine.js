"use strict";
// NewLink's SteamVR driver and streaming server (stream/), which talks directly to NewLink's app on the headset.
//
// Installing it copies the driver out of the app folder, registers it with SteamVR and enables it the first time. The
// value it replaces is saved first and put back exactly when it is removed (uninstall). SteamVR must be closed while
// this runs (it rewrites its settings on exit). Otherwise NewLink keeps out of the user's SteamVR settings: the stream
// settings go to NewLink's own file (writeDriverSettings), which can be written at any time, and the driver only takes
// the headset in SteamVR starts that are NewLink's (stream/driver/driver.cpp, Provider::Init).
//
// After the first install the driver's enable switch is the user's (SteamVR, Manage add-ons): they turn NewLink off
// there to use Virtual Desktop, ALVR or Steam Link, and the app warns while it is off (driverState) instead of turning
// it back on. NewLink's driver is made SteamVR's HMD driver (steamvr/forcedDriver) only for the next start, when NewLink
// itself starts SteamVR (o.forceNext) with its driver on: the driver takes the setting back as soon as it loads
// (restoring the user's own value, kept in driver_newlink/forcedDriverBefore). driver_newlink/forcedAt dates the
// request: a flag left behind (a start that never happened, an older version) must not hand the next SteamVR started
// by another app (Virtual Desktop, Steam Link...) to NewLink, so the driver only honours a recent one.
const fs = require("fs");
const path = require("path");

const NAME = "newlink";
const vrpathFile = () => path.join(process.env.LOCALAPPDATA || "", "openvr", "openvrpaths.vrpath");
const installDir = () => path.join(process.env.LOCALAPPDATA || "", "NewLink", "steamvr", NAME);
const backupFile = () => path.join(process.env.APPDATA || "", "NewLink", "engine-backup.json");
const norm = (p) => String(p).replace(/\\/g, "/").replace(/\/+$/, "").toLowerCase();
const isOurs = (p) => norm(p).endsWith("/newlink/steamvr/" + NAME);

// Settings NewLink changes, as [section, key, value when the engine is on, set on the first install only].
const OVERRIDES = [
  ["driver_newlink", "enable", true, true],
];
// Settings older versions changed and NewLink no longer touches, as [section, key, the value NewLink set]: put back
// from the backup while they still hold that value. driver_pico/enable was turned off for good, which broke PICO
// Connect for people who use both; the one-start steamvr/forcedDriver is enough to keep NewLink's headset first when
// NewLink starts SteamVR.
const LEGACY_OVERRIDES = [
  ["driver_pico", "enable", false],
];
// Keys of the driver_newlink section kept in steamvr.vrsettings: the add-on switch and SteamVR's safe mode (SteamVR's),
// forcedAt and forcedDriverBefore (they go with steamvr/forcedDriver), the driver's own memory of the last headset
// (moved to its state file by the driver itself) and settings only set by hand for development. Every other key is a
// stream setting older versions wrote there: removed once NewLink's own settings file exists.
const SECTION_KEEP = new Set(["enable", "blocked_by_safe_mode", "forcedAt", "forcedDriverBefore", "headsetFov", "headsetModel",
  "iconSet", "headsetHost", "frameSync", "universeId", "alwaysActivate", "warpCenterPercent", "warpEdgePercent"]);

/** NewLink's own folder, %LOCALAPPDATA%\NewLink, shared with the driver. */
const dataDir = () => path.join(process.env.LOCALAPPDATA || "", "NewLink");
const driverSettingsFile = () => path.join(dataDir(), "driver-settings.txt");
const sessionFile = () => path.join(dataDir(), "session.txt");
const driverStatusFile = () => path.join(dataDir(), "driver-status.txt");

/** Writes a file aside and moves it over the old one, so a reader never gets half of it. */
function writeAtomic(file, text) {
  fs.mkdirSync(path.dirname(file), { recursive: true });
  const tmp = file + ".newlink.tmp";
  fs.writeFileSync(tmp, text);
  fs.renameSync(tmp, file);
}

/** "key=value" lines, as the driver reads them (stream/driver/driver.cpp, ReadKeyValues). */
function keyValueText(values) {
  return Object.keys(values).filter((k) => values[k] !== undefined && values[k] !== null)
    .map((k) => `${k}=${String(values[k]).replace(/[\r\n]/g, " ")}\n`).join("");
}
function parseKeyValues(text) {
  const out = {};
  for (const line of String(text).split(/\r?\n/)) {
    const i = line.indexOf("=");
    if (i > 0) out[line.slice(0, i).trim()] = line.slice(i + 1).trim();
  }
  return out;
}

/**
 * The settings the driver reads when SteamVR starts (resolution, bitrate, codec, audio, tracking...), in NewLink's own
 * file instead of steamvr.vrsettings: written at any time, SteamVR running or not (they take effect at the next start;
 * the live ones also go through writeStreamLive). Returns false if the file could not be written.
 */
function writeDriverSettings(values, file = driverSettingsFile()) {
  try { writeAtomic(file, keyValueText(values)); return true; } catch (_) { return false; }
}

/**
 * Tells the driver that the NewLink app runs with a headset connected to it, so that a SteamVR started by hand (from
 * Steam) meanwhile is NewLink's too. Refreshed every few seconds while the headset stays connected (the driver
 * honours it for 20 s); cleared (headset null) when the headset leaves and when the app closes.
 */
function writeSession(headset, file = sessionFile(), now = Date.now) {
  try {
    if (!headset) { fs.rmSync(file, { force: true }); return true; }
    // address: where the driver connects (out, like the control channel: no firewall rule needed).
    writeAtomic(file, keyValueText({ at: Math.floor(now() / 1000), pid: process.pid, headset: headset.name || "",
      address: headset.address || undefined }));
    return true;
  } catch (_) { return false; }
}

/**
 * Asks the running SteamVR to close through NewLink's driver, the way SteamVR's own Exit does (it saves its settings and
 * tells its apps), instead of killing it. Only an active driver reads the request (readDriverActive); it ignores one
 * older than 30 s. Returns false if the request could not be written.
 */
function requestSteamVRQuit(file = path.join(dataDir(), "steamvr-quit.request"), now = Date.now) {
  try { writeAtomic(file, keyValueText({ at: Math.floor(now() / 1000) })); return true; } catch (_) { return false; }
}

/**
 * Whether the NewLink driver took the headset in the SteamVR that runs now. The driver writes driver-status.txt when
 * it loads (active=1 or 0, with vrserver.exe's process id); null when that is unknown (no file, or the vrserver.exe
 * that wrote it has exited). o: {file, alive(pid)} for tests.
 */
function readDriverActive(o = {}) {
  try {
    const kv = parseKeyValues(fs.readFileSync(o.file || driverStatusFile(), "utf8"));
    const pid = Number(kv.pid);
    const alive = o.alive || ((p) => { try { process.kill(p, 0); return true; } catch (e) { return e.code === "EPERM"; } });
    if (!pid || !alive(pid)) return null;
    return kv.active === "1";
  } catch (_) { return null; }
}

/**
 * Whether SteamVR loads NewLink's driver, from steamvr.vrsettings: "on", "off" (turned off in SteamVR's add-ons) or
 * "safe-mode" (SteamVR blocked it after a crash, until it is turned back on there).
 */
function driverState(st) {
  const d = (st && st.driver_newlink) || {};
  if (d.enable === false) return "off";
  if (d.blocked_by_safe_mode === true) return "safe-mode";
  return "on";
}

/** driverState read from SteamVR's settings file; null when SteamVR or the file is missing. */
function readDriverState(o = {}) {
  try {
    const vpFile = o.vrpaths || vrpathFile();
    const setFile = o.settings || settingsFileFrom(JSON.parse(fs.readFileSync(vpFile, "utf8")));
    if (!setFile || !fs.existsSync(setFile)) return null;
    return driverState(JSON.parse(fs.readFileSync(setFile, "utf8")));
  } catch (_) { return null; }
}

/** Sets steamvr/forcedDriver to NewLink's driver for the next SteamVR start (force) or takes a leftover one back. */
function forceNextStart(st, force, now = Date.now) {
  st.steamvr = st.steamvr || {};
  st.driver_newlink = st.driver_newlink || {};
  const cur = st.steamvr.forcedDriver;
  if (force) {
    if (cur !== NAME) st.driver_newlink.forcedDriverBefore = cur || "";
    st.steamvr.forcedDriver = NAME;
    st.driver_newlink.forcedAt = Math.floor(now() / 1000);   // seconds since 1970, read by the driver
    return true;
  }
  if (cur !== NAME) return false;   // not ours (or none): left alone
  delete st.driver_newlink.forcedAt;
  const before = st.driver_newlink.forcedDriverBefore;
  if (before) st.steamvr.forcedDriver = before; else delete st.steamvr.forcedDriver;
  if (!Object.keys(st.steamvr).length) delete st.steamvr;
  return true;
}

function copyTree(src, dst) {
  fs.mkdirSync(dst, { recursive: true });
  const copied = new Set();
  for (const e of fs.readdirSync(src, { withFileTypes: true })) {
    const s = path.join(src, e.name), d = path.join(dst, e.name);
    if (e.isDirectory()) { copyTree(s, d); continue; }
    const same = fs.existsSync(d) && fs.statSync(d).size === fs.statSync(s).size && fs.readFileSync(d).equals(fs.readFileSync(s));
    if (same) continue;
    try { fs.copyFileSync(s, d); copied.add(e.name); }
    catch (e2) { if (e2.code !== "EBUSY" && e2.code !== "EPERM") throw e2; /* loaded by SteamVR: updated next time */ }
  }
  dropStaleTints(dst, copied);
}

/**
 * SteamVR draws a driver's status icons from tinted copies it makes next to them ("name.<8 hex>.png") and keeps
 * using those while they exist, so redrawn icons would never show. A copy goes when its icon was just replaced or is
 * newer than it; SteamVR makes it again from the new drawing.
 * @param {string} dir  installed folder
 * @param {Set<string>} copied  names of the files copied into it now
 */
function dropStaleTints(dir, copied) {
  for (const name of fs.readdirSync(dir)) {
    const m = /^(.+)\.[0-9a-f]{8}\.png$/i.exec(name);
    if (!m) continue;
    const icon = path.join(dir, m[1] + ".png"), tint = path.join(dir, name);
    try {
      if (copied.has(m[1] + ".png") || (fs.existsSync(icon) && fs.statSync(icon).mtimeMs > fs.statSync(tint).mtimeMs)) fs.unlinkSync(tint);
    } catch (_) { /* in use: next start */ }
  }
}

function writeJson(file, j, indent) {
  fs.mkdirSync(path.dirname(file), { recursive: true });
  const tmp = file + ".newlink.tmp";
  fs.writeFileSync(tmp, JSON.stringify(j, null, indent));
  fs.renameSync(tmp, file);
}

/** steamvr.vrsettings, found through the "config" folder SteamVR lists in openvrpaths.vrpath. */
function settingsFileFrom(vrpaths) {
  const dir = (vrpaths.config || [])[0];
  return dir ? path.join(dir, "steamvr.vrsettings") : null;
}

/**
 * Puts back the settings of LEGACY_OVERRIDES kept in the backup while they still hold NewLink's old value (a value
 * the user changed since stays), and drops them from the backup. Returns true when the backup changed.
 */
function restoreLegacy(st, backup) {
  let touched = false;
  for (const [sec, key, value] of LEGACY_OVERRIDES) {
    if (!backup[sec] || !(key in backup[sec])) continue;
    const was = backup[sec][key];
    if ((st[sec] || {})[key] === value) {
      if (was === null || was === undefined) delete st[sec][key]; else st[sec][key] = was;
      if (!Object.keys(st[sec]).length) delete st[sec];
    }
    delete backup[sec][key];
    if (!Object.keys(backup[sec]).length) delete backup[sec];
    touched = true;
  }
  return touched;
}

/**
 * Installs NewLink's driver in SteamVR (on) or removes it and puts SteamVR's settings back (off).
 * @param {boolean} on
 * @param {object} o {source: folder of the built driver; vrpaths, settings, target, backup: paths overridable for tests;
 *   settingsMoved: the driver's settings are in NewLink's own file (writeDriverSettings), so the copies older
 *   versions kept in steamvr.vrsettings can go;
 *   forceNext: NewLink starts SteamVR right after this (its driver is made the HMD driver for that start only)}
 * @returns {{ok: boolean, reason?: string, active: boolean, changed: boolean, driver?: string}} driver: driverState
 */
function applyEngine(on, o = {}) {
  const vpFile = o.vrpaths || vrpathFile(), target = o.target || installDir(), bkFile = o.backup || backupFile();
  if (!fs.existsSync(vpFile)) return { ok: false, reason: "steamvr-not-installed", active: false, changed: false };
  const vp = JSON.parse(fs.readFileSync(vpFile, "utf8"));
  const setFile = o.settings || settingsFileFrom(vp);
  if (!setFile) return { ok: false, reason: "steamvr-not-installed", active: false, changed: false };
  const st = fs.existsSync(setFile) ? JSON.parse(fs.readFileSync(setFile, "utf8")) : {};
  const list = vp.external_drivers || [];
  const present = list.some(isOurs);
  const backup = fs.existsSync(bkFile) ? JSON.parse(fs.readFileSync(bkFile, "utf8")) : null;

  if (!on) {
    let changed = false;
    if (present) { vp.external_drivers = list.filter((d) => !isOurs(d)); writeJson(vpFile, vp, "\t"); changed = true; }
    if (forceNextStart(st, false)) { writeJson(setFile, st, 3); changed = true; }
    if (backup) {
      // Older versions kept steamvr/forcedDriver in the backup: put it back too.
      if (backup.steamvr && "forcedDriver" in backup.steamvr && (st.steamvr || {}).forcedDriver === undefined) {
        const was = backup.steamvr.forcedDriver;
        if (was !== null && was !== NAME) { st.steamvr = st.steamvr || {}; st.steamvr.forcedDriver = was; }
      }
      for (const [sec, key] of OVERRIDES) {
        const was = (backup[sec] || {})[key];
        st[sec] = st[sec] || {};
        if (was === undefined || was === null) delete st[sec][key]; else st[sec][key] = was;
        if (!Object.keys(st[sec]).length) delete st[sec];
      }
      restoreLegacy(st, backup);
      // The rest of NewLink's section goes too (stream settings of older versions, the driver's memory).
      if (st.driver_newlink) {
        for (const k of Object.keys(st.driver_newlink)) if (k !== "enable") delete st.driver_newlink[k];
        if (!Object.keys(st.driver_newlink).length) delete st.driver_newlink;
      }
      writeJson(setFile, st, 3);
      fs.unlinkSync(bkFile);
      changed = true;
    }
    return { ok: true, active: false, changed };
  }

  if (!o.source || !fs.existsSync(path.join(o.source, "driver.vrdrivermanifest")))
    return { ok: false, reason: "driver-missing", active: false, changed: false };
  copyTree(o.source, target);
  let changed = false;
  if (!present) { vp.external_drivers = list.concat([target.replace(/\\/g, "/")]); writeJson(vpFile, vp, "\t"); changed = true; }
  if (!backup) {
    const saved = {};
    for (const [sec, key] of OVERRIDES) {
      saved[sec] = saved[sec] || {};
      const v = (st[sec] || {})[key];
      saved[sec][key] = v === undefined ? null : v;
    }
    writeJson(bkFile, saved, 2);
  }
  for (const [sec, key, value, firstOnly] of OVERRIDES) {
    if (firstOnly && backup) continue;   // the user's switch after the first install
    st[sec] = st[sec] || {};
    if (st[sec][key] !== value) { st[sec][key] = value; changed = true; }
  }
  if (backup && restoreLegacy(st, backup)) {
    changed = true;
    writeJson(bkFile, backup, 2);
  }
  // Stream settings older versions kept in SteamVR's file go, once they are in NewLink's own file (o.settingsMoved).
  if (o.settingsMoved && st.driver_newlink) {
    for (const k of Object.keys(st.driver_newlink)) {
      if (!SECTION_KEEP.has(k)) { delete st.driver_newlink[k]; changed = true; }
    }
  }
  const driver = driverState(st);
  if (forceNextStart(st, !!o.forceNext && driver === "on")) changed = true;
  if (changed) writeJson(setFile, st, 3);
  return { ok: true, active: true, changed, driver };
}

// Settings the NewLink driver reads when SteamVR starts.
const NEWLINK_KEYS = ["game.resolution", "game.bitrate", "game.adaptiveBitrate", "game.foveated", "game.foveaPreset", "game.foveaSize", "game.foveaQuality", "game.codec", "game.tenBit", "game.sharpenRate",
  "game.edgeCompression", "game.colorMode", "game.saturation", "game.superResolutionMode", "audio.headsetVolume", "audio.micVolume", "audio.micDenoise",
  "audio.micEnabled", "audio.source", "game.handTracking", "game.handSmoothing", "game.handSeparateRing",
  "lab.faceTrackingMode", "lab.faceTrackingSend", "lab.bodyTracking", "bodyPoints"];

/**
 * The driver_newlink values that follow the streaming tab: per-eye render size from the resolution preset, the
 * bitrate split between the two eyes, HEVC or H.264 and colour mode. Sharpening applies to the full-size picture
 * on the PC before encoding (sharpenPercent, from the sharpness slider; 0: off), and edge compression encodes
 * the picture smaller (warpEncodeSize: a sharp zone, then a smooth fall to the borders), expanded back by the
 * headset (less bitrate and encoder time, softer outside the zone).
 * @param {object} game     settings.game
 * @param {object} widths   resolution preset -> per-eye width (resolutions.js RESOLUTIONS)
 */
// Edge compression and the foveated encoder (nl_protocol.h, EdgeWarp): the sharp zone covers FOVEA_SIZE percent of
// each axis at the render's density (1:1), and the density falls linearly to FOVEA_QUALITY percent of it at the
// picture's borders. Three presets set both (FOVEA_PRESETS, from the lightest to the sharpest); the custom one takes
// the sliders. The encoded size follows from them, the zone plus the falling sides at half their fall on average:
// size * (zone + (1 - zone) * (1 + quality) / 2), rounded up to 16 px for the decoders and at most ENCODE_MAX. Above it
// the driver shrinks the sharp zone to keep it 1:1. The defaults are the tuned ones: 2208 px renders encode 1632 px, a
// 30 % zone.
// Only the linear fall: compared in a PICO 4 Pro (2026-12-01), smoother curves (S, fast or late drop) hid the zone's
// edge better but made blocky noise whenever the zone followed the eyes, at any border quality, as each move bent
// their steep middle part in a way the encoder could not predict from the last picture.
// The app shows the size doubled: its slider's 100 % is a zone of half the picture, the largest worth having (a 47 %
// zone already looked like most of the view in a PICO 4 Pro).
const FOVEA_SIZE = { def: 30, min: 15, max: 50 };
const FOVEA_QUALITY = { def: 25, min: 10, max: 70 };
// Keep in step with app/ui/app.js FOVEA_PRESETS. "balanced" is the tuned default.
const FOVEA_PRESETS = {
  light: { size: 20, quality: 15 },
  balanced: { size: 30, quality: 25 },
  sharp: { size: 45, quality: 45 },
};
// The largest encoded size: what a PICO 4 Pro decodes for both eyes at 90 Hz (about 8 ms a frame at 2208 px, measured
// 2026-12-01) and an RTX 4070 laptop GPU encodes in time (at 2592 px it fell to 63-79 pictures a second).
const ENCODE_MAX = 2208;
const pctIn = (v, r) => { const n = Number(v); return Number.isFinite(n) ? Math.round(Math.min(r.max, Math.max(r.min, n))) : r.def; };
/** The sharp zone's size and the border quality in percent: the preset's, or the custom mode's. */
function foveaValues(game = {}) {
  if (game.foveaPreset === "custom") {
    // The size to the half percent: the app's slider moves by 2.5 (5 % shown).
    return { size: Math.round(Math.min(FOVEA_SIZE.max, Math.max(FOVEA_SIZE.min, Number(game.foveaSize))) * 2) / 2 || FOVEA_SIZE.def,
      quality: pctIn(game.foveaQuality, FOVEA_QUALITY) };
  }
  return Object.assign({}, FOVEA_PRESETS[game.foveaPreset] || FOVEA_PRESETS.balanced);
}
function warpEncodeSize(eyeSize, game = {}) {
  const f = foveaValues(game), zone = f.size / 100, quality = f.quality / 100;
  return Math.min(ENCODE_MAX, Math.ceil(eyeSize * (zone + (1 - zone) * (1 + quality) / 2) / 16) * 16);
}

function newlinkStreamSettings(game = {}, widths = {}) {
  const preset = widths[game.resolution] || widths.hd || { width: 2208, defaultBitrate: 100 };
  const eyeSize = preset.width;
  const mbps = Number((game.bitrate || {})[game.resolution]) || preset.defaultBitrate || 100;
  const rate = Number(game.sharpenRate);
  const out = {
    eyeSize,
    // Edge compression and the foveated encoder both squeeze the picture; the foveated one moves the sharp zone.
    encodeSize: game.edgeCompression || game.foveated ? warpEncodeSize(eyeSize, game) : 0,
    bitrateKbps: Math.round(mbps * 1000 / 2),
    adaptiveBitrate: game.adaptiveBitrate === false ? 0 : 1,   // up to bitrateKbps, on unless turned off, applied at once
    foveaGaze: game.foveated ? 1 : 0,   // the sharp zone follows the eyes; live while the size stays
    codec: game.codec === "avc" ? "h264" : "hevc",
    // HEVC Main10: smoother gradients in dark scenes at the same cost; on unless turned off, 8-bit if the GPU refuses.
    tenBit: game.codec !== "avc" && game.tenBit !== false ? 1 : 0,
    colorMode: ["default", "rec2020", "hsv1_4"].includes(game.colorMode) ? game.colorMode : "default",
  };
  // The border's density: the driver sizes the sharp zone from it and the encoded size, keeping the zone 1:1.
  if (out.encodeSize) {
    const f = foveaValues(game);
    out.warpEdgePercent = f.quality;
  }
  out.sharpenPercent = Number.isFinite(rate) ? Math.round(Math.min(100, Math.max(0, rate))) : 0;
  // Saturated colour mode: the HSV saturation factor in percent (140 unless set).
  const sat = Number(game.saturation);
  out.saturationPercent = Number.isFinite(sat) && sat > 0 ? Math.round(Math.min(200, Math.max(100, sat))) : 140;
  // PICO headsets: the compositor super resolution of the video (NGSR unless GSR or off is chosen), applied at once.
  out.superResolution = ["ngsr", "gsr", "off"].includes(game.superResolutionMode) ? game.superResolutionMode : "ngsr";
  return out;
}

/**
 * The driver_newlink values that follow the audio tab: the volume of the PC sound sent to the
 * headset (0..100 %), of the headset microphone played to Windows (0..200 %, above 100 louder) and the headset's
 * noise suppressor (NewLink's headset app; its echo canceller always runs).
 * @param {object} audio  settings.audio
 */
function newlinkAudioSettings(audio = {}) {
  const pct = (v, max) => { const n = Number(v); return Number.isFinite(n) ? Math.round(Math.min(max, Math.max(0, n))) : 100; };
  return {
    headsetVolume: pct(audio.headsetVolume, 100),
    micVolume: pct(audio.micVolume, 200),
    micNoiseSuppression: audio.micDenoise === false ? 0 : 1,
    micEnabled: audio.micEnabled === false ? 0 : 1,   // shared with the headset menu's microphone button
    audioDevice: audioDevice(audio.source),
  };
}

/**
 * The driver's audioDevice for the audio tab's sound source (AudioCapture): "" automatic (every hardware output a
 * program plays on, so a software mixer's final mix), "off", or the outputs picked, separated by "|".
 * @param {string} source  "auto" (default), "off", or output names separated by "|"
 */
/**
 * The volume and microphone last changed in the headset's game menu, as the NewLink driver hands them to the app
 * (StreamServer::WriteHeadsetAudio): {volume, mic, at} or null.
 */
function readHeadsetAudio(file = path.join(process.env.LOCALAPPDATA || "", "NewLink", "headset-audio.txt")) {
  try {
    const at = fs.statSync(file).mtimeMs;
    const v = {};
    for (const l of fs.readFileSync(file, "utf8").split(/\r?\n/)) { const m = /^(\w+)=(-?\d+)$/.exec(l.trim()); if (m) v[m[1]] = Number(m[2]); }
    if (!Number.isFinite(v.volume) || !Number.isFinite(v.mic)) return null;
    return { volume: Math.min(100, Math.max(0, v.volume)), mic: v.mic !== 0, at };
  } catch (_) { return null; }
}

function audioDevice(source) {
  if (typeof source !== "string" || source === "" || source === "auto") return "";
  if (source === "off") return "off";
  return source.split("|").map((s) => s.trim()).filter(Boolean).join("|");
}

// Body points of the tracking tab, in the driver's names (driver.cpp kBodyPoints).
const BODY_POINTS = ["waist", "chest", "hips", "knees", "ankles", "shoulders", "elbows", "wrists"];

/**
 * The driver_newlink values that follow the tracking tab: face tracking mode (0 off, 1 face, 4 face and eyes; the
 * face goes to NewLink's VRCFaceTracking module on port 29763) and the body points that get a SteamVR tracker
 * ("waist,knees,ankles", empty: none).
 * @param {object} settings  the settings ({lab, bodyPoints})
 */
const smoothing = (v) => { const n = Number(v); return Number.isFinite(n) ? Math.round(Math.min(100, Math.max(0, n))) : 30; };
function newlinkTrackingSettings(settings = {}) {
  const lab = settings.lab || {}, points = settings.bodyPoints || {}, game = settings.game || {};
  const mode = Number(lab.faceTrackingMode);
  return {
    handTracking: game.handTracking ? 1 : 0,   // controllers put down become the tracked hands
    handSmoothing: smoothing(game.handSmoothing),   // 0..100 %, applied at once
    handSeparateRing: game.handSeparateRing === false ? 0 : 1,   // on unless turned off, applied at once
    faceTracking: mode === 1 || mode === 4 ? mode : 0,
    faceSend: lab.faceTrackingSend === false ? 0 : 1,   // the toggle: on unless turned off, applied at once
    faceProtocol: 1,
    bodyTrackers: lab.bodyTracking ? BODY_POINTS.filter((p) => points[p]).join(",") : "",
  };
}

/**
 * Stops or resumes the NewLink driver's stream without closing SteamVR: the driver watches this file
 * (StreamServer::StopFlagLoop) and drops the headset link while it exists.
 */
const streamStopFile = () => path.join(process.env.LOCALAPPDATA || "", "NewLink", "stream-stopped");
function setStreamStopped(stopped, file = streamStopFile()) {
  try {
    if (stopped) { fs.mkdirSync(path.dirname(file), { recursive: true }); fs.writeFileSync(file, new Date().toISOString()); }
    else fs.rmSync(file, { force: true });
    return true;
  } catch (_) { return false; }
}

// Settings the running NewLink driver applies at once (StreamServer::ApplyLive): colours, sharpening, super resolution,
// bitrate, the encoded size and sharp zone (so the streaming presets), volumes, hands. The others (render resolution,
// codec, refresh rate, face and body tracking...) need SteamVR to restart.
const LIVE_KEYS = ["game.colorMode", "game.saturation", "game.superResolutionMode", "game.adaptiveBitrate", "game.sharpenRate",
  "game.bitrate", "game.foveated", "game.edgeCompression", "game.foveaPreset", "game.foveaSize", "game.foveaQuality",
  "audio.headsetVolume", "audio.micVolume", "audio.micDenoise", "audio.micEnabled", "audio.source", "game.handTracking", "game.handSmoothing",
  "game.handSeparateRing", "lab.faceTrackingSend"];
// The same in the driver's own names: the values written to the live file (writeStreamLive). A change to any other
// driver value waits for SteamVR to restart.
const LIVE_DRIVER_KEYS = ["colorMode", "saturationPercent", "superResolution", "sharpenPercent", "headsetVolume", "micVolume",
  "micNoiseSuppression", "micEnabled", "audioSource", "faceSend", "handTracking", "handSmoothing", "handSeparateRing", "adaptiveBitrate",
  "foveaGaze", "bitrateKbps", "encodeSize", "warpEdgePercent"];

/**
 * Hands the stream settings to the running NewLink driver: SteamVR rewrites its own settings file when it exits, so
 * while it runs they go to this file, which the driver watches (StreamServer::LiveSettingsPath), as "key=value" lines.
 * The desktop streamer (stream/desktop) reads the headset volume from it too.
 * @param {object} values  newlinkStreamSettings() and newlinkAudioSettings() output
 */
const streamLiveFile = () => path.join(process.env.LOCALAPPDATA || "", "NewLink", "stream-live.txt");
function writeStreamLive(values, file = streamLiveFile()) {
  try {
    const keys = LIVE_DRIVER_KEYS;
    // The sound source goes as "auto" (an empty value reads as a missing key).
    const v = values.audioDevice === undefined ? values : Object.assign({ audioSource: values.audioDevice || "auto" }, values);
    const text = keys.filter((k) => v[k] !== undefined).map((k) => `${k}=${v[k]}\n`).join("");
    fs.mkdirSync(path.dirname(file), { recursive: true });
    fs.writeFileSync(file, text);
    return true;
  } catch (_) { return false; }
}

/**
 * Removes the "progressive trigger" driver older NewLink versions registered (newlink_fingers): it only worked with
 * another streaming app's driver, NewLink's own bends the index with the trigger. Returns true when it was there.
 */
function removeOldFingersDriver(o = {}) {
  const vpFile = o.vrpaths || vrpathFile();
  const dir = o.target || path.join(process.env.LOCALAPPDATA || "", "NewLink", "steamvr", "newlink_fingers");
  let changed = false;
  try {
    const vp = JSON.parse(fs.readFileSync(vpFile, "utf8"));
    const list = vp.external_drivers || [];
    const kept = list.filter((d) => !norm(d).endsWith("/newlink/steamvr/newlink_fingers"));
    if (kept.length !== list.length) { vp.external_drivers = kept; writeJson(vpFile, vp, "\t"); changed = true; }
  } catch (_) { /* SteamVR not installed */ }
  try { if (fs.existsSync(dir)) { fs.rmSync(dir, { recursive: true, force: true }); changed = true; } } catch (_) { /* loaded: next time */ }
  return changed;
}

module.exports = {
  writeDriverSettings, writeSession, readDriverActive, requestSteamVRQuit, parseKeyValues, driverSettingsFile, sessionFile, driverStatusFile,
  removeOldFingersDriver, applyEngine, driverState, readDriverState, installDir, backupFile, NAME, NEWLINK_KEYS, LIVE_KEYS, LIVE_DRIVER_KEYS, newlinkStreamSettings, warpEncodeSize, newlinkAudioSettings, newlinkTrackingSettings, setStreamStopped, writeStreamLive, readHeadsetAudio,
};
