"use strict";
// Starting SteamVR, in one of two ways (settings.steamvr.launchMode):
//  - "steam" (default): through Steam (steam://rungameid/250820), which gives SteamVR its usual Steam interface.
//    Steam has a bug: once SteamVR is closed, Steam often still believes it runs (HKCU\Software\Valve\Steam\Apps\250820
//    keeps Running = 1, and Steam holds that state in memory until it restarts), so the link does nothing. NewLink
//    detects that state from the PC and offers to restart Steam first. From the headset (startSteamVRUnattended) it
//    tries the link anyway and checks that SteamVR appears. The flag only matters while Steam runs: once Steam is
//    closed it often stays at 1, and the link then simply starts Steam and SteamVR.
//  - "direct": SteamVR's own launcher (vrstartup.exe, found through %LOCALAPPDATA%\openvr\openvrpaths.vrpath), which
//    does not ask Steam and so always works, but without the Steam interface.
const fs = require("fs");
const path = require("path");
const { spawn, execFile, execFileSync } = require("child_process");

const STEAM_LINK = "steam://rungameid/250820";
const STEAM_KEY = "HKCU\\Software\\Valve\\Steam";

/** vrstartup.exe of the SteamVR runtime OpenVR points to, or null. */
function vrStartup(localAppData = process.env.LOCALAPPDATA || "") {
  try {
    const paths = JSON.parse(fs.readFileSync(path.join(localAppData, "openvr", "openvrpaths.vrpath"), "utf8").replace(/^﻿/, ""));
    for (const root of [].concat(paths.runtime || [])) {
      const exe = path.join(String(root), "bin", "win64", "vrstartup.exe");
      if (fs.existsSync(exe)) return exe;
    }
  } catch (_) { /* no OpenVR paths file */ }
  return null;
}

/** Value of a registry entry as text (reg query output), or null. */
function regValue(key, name, run = execFileSync) {
  try {
    const out = String(run("reg", ["query", key, "/v", name], { windowsHide: true, timeout: 5000 }));
    const m = new RegExp("\\s" + name + "\\s+REG_\\w+\\s+(.*)").exec(out);
    return m ? m[1].trim() : null;
  } catch (_) { return null; }
}

/** True when a process with this image name (e.g. "steam.exe") runs. */
function processRunning(image, run = execFileSync) {
  try {
    const out = String(run("tasklist", ["/FI", "IMAGENAME eq " + image, "/NH", "/FO", "CSV"], { windowsHide: true, timeout: 5000 }));
    return out.toLowerCase().includes('"' + image.toLowerCase() + '"');
  } catch (_) { return false; }
}

/** True when steam.exe runs. */
function steamRunning(run = execFileSync) { return processRunning("steam.exe", run); }

/** Waits up to `ms` for SteamVR's server (vrserver.exe) to appear. o.isUp: async () => boolean, for tests. */
async function waitForSteamVR(ms, o = {}) {
  const isUp = o.isUp || (async () => processRunning("vrserver.exe"));
  for (let t = 0; t < ms; t += 500) {
    if (await isUp()) return true;
    await new Promise((r) => setTimeout(r, 500));
  }
  return isUp();
}

/**
 * Starts SteamVR through Steam from the headset, where nobody can be asked. The Steam link comes first even when
 * Steam's flag says SteamVR already runs (the flag is often a leftover); only if SteamVR does not appear within 15 s
 * is Steam restarted (when no Steam game runs) and the link opened again, and only then SteamVR's own launcher, which
 * starts SteamVR offline. Returns the steps taken. o: {mode, openLink, log, wait (for tests), restart (for tests)}.
 */
async function startSteamVRUnattended(o = {}) {
  const log = o.log || (() => {});
  // Called right before each start: Steam restarting can rewrite SteamVR's driver list (o.beforeStart puts it back).
  const start = (mode) => { if (o.beforeStart) o.beforeStart(); return startSteamVR({ mode, openLink: o.openLink }); };
  if (o.mode === "direct") return { via: start("direct") };
  const wait = o.wait || ((ms) => waitForSteamVR(ms));
  const stuck = steamThinksSteamVRRuns();
  start("steam");
  if (await wait(15000)) return { via: "steam", stuck };
  log({ kind: "steamvr-not-started", via: "steam", stuck });
  if (!(o.gameRunning || steamGameRunning)()) {
    const r = await (o.restart || (() => shutdownSteam({ isRunning: async () => steamRunning() })))();
    log(Object.assign({ kind: "steam-restart" }, r));
    if (r.ok) {
      start("steam");
      if (await wait(45000)) return { via: "steam", stuck, restartedSteam: true };
    }
  }
  return { via: start("direct"), stuck, fallback: true };
}

/**
 * True when a running Steam believes SteamVR runs; call it only while vrserver.exe is not running. With Steam closed
 * the registry flag is a leftover and means nothing (it used to send every headset launch to SteamVR's own launcher,
 * which starts SteamVR offline). steamUp: whether steam.exe runs (looked up when omitted).
 */
function steamThinksSteamVRRuns(run, steamUp) {
  if (!(steamUp === undefined ? steamRunning() : steamUp)) return false;
  const v = regValue(STEAM_KEY + "\\Apps\\250820", "Running", run);
  return v !== null && Number(v) !== 0;
}

// SteamVR companion apps (overlays and tools that live alongside SteamVR): Steam reports them as the running app,
// sometimes long after SteamVR closed (OVR Toolkit's settings window keeps it set), but restarting Steam loses nothing
// of a game. OVR Toolkit, OVR Advanced Settings, XSOverlay, fpsVR, Desktop+ (and SteamVR itself).
const VR_COMPANION_APPS = new Set([1068820, 1009850, 1173510, 908520, 1494460, 250820]);

/** True when Steam runs a game other than SteamVR or a SteamVR companion app (restarting Steam would close it). */
function steamGameRunning(run) {
  const v = regValue(STEAM_KEY, "RunningAppID", run);
  const id = v === null ? 0 : Number(v);
  return id !== 0 && !VR_COMPANION_APPS.has(id);
}

function steamExe(run) {
  const v = regValue(STEAM_KEY, "SteamExe", run);
  return v && fs.existsSync(v) ? path.normalize(v) : null;
}

/**
 * Starts SteamVR; returns how ("vrstartup" or "steam"). o.mode: "steam" (default) or "direct"; o.openLink opens a URL
 * (shell.openExternal in Electron). "direct" falls back to Steam when vrstartup.exe is missing.
 */
function startSteamVR(o = {}) {
  const exe = o.mode === "direct" ? vrStartup(o.localAppData) : null;
  if (exe) {
    spawn(exe, [], { detached: true, stdio: "ignore", windowsHide: false, cwd: path.dirname(exe) }).unref();
    return "vrstartup";
  }
  if (o.openLink) o.openLink(STEAM_LINK);
  else spawn("cmd.exe", ["/c", "start", "", STEAM_LINK], { detached: true, stdio: "ignore", windowsHide: true }).unref();
  return "steam";
}

/**
 * Closes Steam the way its own menu does (steam.exe -shutdown) and waits until it is gone (up to 30 s). Starting
 * SteamVR through the Steam link afterwards starts Steam again. o.isRunning: async () => boolean (steam.exe present).
 */
async function shutdownSteam(o) {
  const exe = steamExe();
  if (!exe) return { ok: false, reason: "steam-not-found" };
  await new Promise((resolve) => execFile(exe, ["-shutdown"], { windowsHide: true, timeout: 15000 }, () => resolve()));
  for (let i = 0; i < 60; i++) {
    if (!(await o.isRunning())) return { ok: true };
    await new Promise((r) => setTimeout(r, 500));
  }
  return { ok: false, reason: "steam-still-running" };
}

module.exports = {
  startSteamVR, startSteamVRUnattended, waitForSteamVR, vrStartup, steamThinksSteamVRRuns, steamRunning, steamGameRunning,
  processRunning, shutdownSteam, regValue, STEAM_LINK,
};
