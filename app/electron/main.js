"use strict";
// NewLink, Electron main process: window, settings, diagnostics, update check, NewLink's SteamVR driver (installed and
// configured here, engine.js) and the control channel of NewLink's headset app (headset-control.js).
const { app, BrowserWindow, ipcMain, protocol, net, shell } = require("electron");
const os = require("os");
const path = require("path");
const fs = require("fs");
const { execFile, spawn, fork } = require("child_process");
const { pathToFileURL } = require("url");

const ROOT = path.join(__dirname, "..", "..");              // resources/app (same layout as the repository)
const APP_INFO = JSON.parse(fs.readFileSync(path.join(ROOT, "app", "app.json"), "utf8"));
const { checkForUpdate } = require(path.join(ROOT, "src", "update", "update.js"));
const { identify } = require(path.join(ROOT, "src", "device", "models.js"));
const vrcft = require(path.join(ROOT, "src", "service", "vrcft.js"));
const vrcftView = () => vrcft.status({ root: ROOT, appData: app.getPath("appData") });
const { startSteamVR, startSteamVRUnattended, steamThinksSteamVRRuns, steamGameRunning, shutdownSteam, vrStartup } = require(path.join(ROOT, "src", "service", "steamvr.js"));
const diagnostics = require(path.join(ROOT, "src", "service", "diagnostics.js"));
const steamvrLaunchMode = () => (settings.steamvr && settings.steamvr.launchMode === "direct" ? "direct" : "steam");
/**
 * Starts SteamVR the way the settings say (src/service/steamvr.js). Through Steam, a Steam that still believes SteamVR
 * runs would ignore the request: say so ("steam-stuck") so the page can restart Steam (opts.restartSteam), by itself
 * when settings.steamvr.autoRestartSteam is on and no Steam game would be closed (gameRunning).
 */
async function launchSteamVRNow(opts = {}) {
  // NewLink's driver turned off in SteamVR's add-ons (to use another streaming app): SteamVR would start without it.
  const driver = readDriverState();
  if (driver && driver !== "on") { sessionLog({ kind: "steamvr-start", skipped: "driver-" + driver }); return { ok: false, reason: "driver-" + driver }; }
  const mode = steamvrLaunchMode();
  if (mode === "steam") {
    if (opts.restartSteam) {
      const r = await shutdownSteam({ isRunning: async () => (await processes()).has("steam.exe") });
      sessionLog(Object.assign({ kind: "steam-restart" }, r));
      if (!r.ok) return { ok: false, reason: r.reason };
    } else {
      // Steam can take a moment to clear its flag after SteamVR closes: only a lasting flag means it is stuck.
      let stuck = steamThinksSteamVRRuns();
      for (let i = 0; stuck && i < 6; i++) { await new Promise((r) => setTimeout(r, 500)); stuck = steamThinksSteamVRRuns(); }
      if (stuck) {
        const gameRunning = steamGameRunning();
        sessionLog({ kind: "steam-stuck", gameRunning });
        return { ok: false, reason: "steam-stuck", gameRunning };
      }
    }
  }
  // Steam or a SteamVR that did not shut down cleanly can rewrite SteamVR's driver list: the engine (its driver and
  // settings) is applied again right before every start, so SteamVR always finds it.
  if (!service.steamvrRunning) syncEngine({ forceNext: true });
  const via = startSteamVR({ mode, openLink: (u) => shell.openExternal(u) });
  sessionLog({ kind: "steamvr-start", via });
  return { ok: true, via };
}
const { applyEngine, readDriverState, removeOldFingersDriver, NEWLINK_KEYS, LIVE_DRIVER_KEYS, newlinkStreamSettings, newlinkAudioSettings, newlinkTrackingSettings, readHeadsetAudio,
  setStreamStopped, writeStreamLive, writeDriverSettings, writeSession, readDriverActive, requestSteamVRQuit, parseKeyValues, driverSettingsFile } =
  require(path.join(ROOT, "src", "service", "engine.js"));
const ENGINE_DRIVER = path.join(ROOT, "steamvr", "newlink");
// Desktop mode of the NewLink headset app: stream/desktop/desktop.cpp, started when the headset asks for it.
const DESKTOP_EXE = path.join(ROOT, "desktop", "newlink_desktop.exe");
// Performance analysis of this PC (src/service/performance.js): the analyzer, and where its result is kept.
const performance = require(path.join(ROOT, "src", "service", "performance.js"));
const ANALYZER_EXE = path.join(ROOT, "analyzer", "newlink_analyzer.exe");
let analysisRunning = false;
const { HeadsetControl, loadPcId } = require(path.join(ROOT, "src", "service", "headset-control.js"));
const { PairingStore } = require(path.join(ROOT, "src", "service", "headset-pairing.js"));
const { LiveStats } = require(path.join(ROOT, "src", "stats", "live.js"));
const live = new LiveStats({ onUpdate: (s) => sendToWindow("newlink:stats", s),
  headset: () => (service.appHeadset ? { address: service.appHeadset.address, telemetry: appTelemetry() } : null) });
const { LoggerControl } = require(path.join(ROOT, "src", "service", "logger.js"));
const logger = new LoggerControl({ appDir: path.dirname(process.execPath), isRunning: async () => loggerProcessIn(await processes()) });
// "VR Session Logger" was the logger's previous name: a separate install of it may still run.
function loggerProcessIn(p) { return p.has("vrperformancelogger.exe") || p.has("vrsessionlogger.exe"); }
/** Starts or stops the VR Performance Logger to match the "record my sessions" option. */
async function syncLogger() {
  try {
    // Written before a start, so a logger NewLink starts reads it at once; a running one picks it up within 10 s.
    try { logger.writeOptions({ sampleSec: settings.logger && settings.logger.sampleSec }); }
    catch (e) { sessionLog({ kind: "error", where: "logger.writeOptions", message: String(e) }); }
    const r = await (settings.logger && settings.logger.enabled ? logger.start() : logger.stop());
    setTimeout(() => superviseService().catch(() => {}), 1500);   // refresh the running state shown on the page
    return r;
  } catch (e) { return { ok: false, reason: e.message }; }
}
const { RESOLUTIONS } = require(path.join(ROOT, "src", "config", "resolutions.js"));
const { readJsonFile, writeJsonFile } = require(path.join(ROOT, "src", "config", "store.js"));
const profiles = require(path.join(ROOT, "src", "config", "profiles.js"));
const presetSets = require(path.join(ROOT, "src", "presets", "sets.js"));
const guide = require(path.join(ROOT, "src", "config", "guide.js"));

app.setName(APP_INFO.name);
app.setPath("userData", path.join(app.getPath("appData"), "NewLink"));
const SETTINGS_FILE = path.join(app.getPath("userData"), "settings.json");

protocol.registerSchemesAsPrivileged([{ scheme: "newlink", privileges: { standard: true, secure: true, supportFetchAPI: true } }]);

// ------------------------------------------------------------------ settings (NewLink's own file)
const DEFAULT_EXTRA = {
  bodyPoints: { waist: true, chest: true, hips: false, knees: true, ankles: true, shoulders: false, elbows: false, wrists: false },
};
function readJson(file) { return readJsonFile(file).value; }
// settings.json holds the global settings and one profile per registered headset (src/config/profiles.js);
// `settings` is the flat view of the global settings and the active profile, `profileFile` the whole file.
let profileFile = null;
let activeProfile = profiles.DEFAULT_PROFILE;
// Profile shown and edited in the window: the active one, or another headset's, edited without touching the session.
let viewedProfile = profiles.DEFAULT_PROFILE;
function loadSettings() {
  const own = readJsonFile(SETTINGS_FILE);
  // An unreadable file is kept aside (never silently replaced) and the problem goes to session.log.
  if (own.status === "unreadable") sessionLog({ kind: "error", where: "loadSettings", message: own.error, keptAs: own.keptAs || null });
  if (profiles.isProfileFile(own.value)) profileFile = profiles.normalize(own.value);
  else {
    // Schema 1 (or first start): the current settings become the default profile, which the first headset to connect
    // starts from. The old file is kept as settings.schema1.json, which an older NewLink can be pointed back to.
    if (own.value) try { fs.copyFileSync(SETTINGS_FILE, SETTINGS_FILE.replace(/.json$/, ".schema1.json"), fs.constants.COPYFILE_EXCL); } catch (_) { /* already kept */ }
    profileFile = profiles.normalize(profiles.migrate(own.value || {}));
    sessionLog({ kind: "settings-migrated", schema: profiles.SCHEMA, profile: profileFile.global.lastUsedDeviceId });
  }
  activeProfile = viewedProfile = profileFile.global.lastUsedDeviceId;
  // A fresh install (no settings.json yet) opens the getting-started guide once (src/config/guide.js).
  return guide.markFirstStart(withDefaults(profiles.view(profileFile, activeProfile)), own.status);
}
/** Fills the groups NewLink needs (a new profile or an older file may lack them). */
function withDefaults(s) {
  for (const [k, v] of Object.entries(DEFAULT_EXTRA)) if (!s[k]) s[k] = JSON.parse(JSON.stringify(v));
  s.general = Object.assign({}, s.general || {});
  s.steamvr = Object.assign({ launchMode: "steam", autoRestartSteam: false }, s.steamvr || {});
  s.logger = Object.assign({ enabled: false, sampleSec: 1 }, s.logger || {});
  s.logger.sampleSec = LoggerControl.sampleSec(s.logger.sampleSec);
  // Headset microphone: found by itself (a virtual audio cable) unless picked by hand. Older versions also kept an
  // engine and headset app choice here, gone with the only one left.
  s.engine = Object.assign({ micAuto: true, micDevice: "" }, s.engine || {});
  delete s.engine.mode;
  delete s.engine.headsetApp;
  return s;
}
let settings;
/** Writes settings.json; `keys` (names only, never values) go to session.log so a lost change can be traced. */
function saveSettings(keys) {
  fs.mkdirSync(path.dirname(SETTINGS_FILE), { recursive: true });
  profiles.split(profileFile, settings, activeProfile);
  const r = writeJsonFile(SETTINGS_FILE, profileFile);
  if (keys || r.fallback || r.attempts > 1) sessionLog({ kind: "settings-saved", keys: keys || null, attempts: r.attempts, fallback: r.fallback });
}
/**
 * A headset connected: its profile becomes the active one (created from the current settings when the headset is new)
 * and the last used. Returns true when the settings changed, then sent to the window, the session and the engine.
 */
function useHeadsetProfile(rawKey, name, via) {
  if (!rawKey || !profileFile) return false;
  const key = profiles.resolve(profileFile, rawKey);   // a merged identifier stands for the entry it was merged into
  const known = !!profileFile.profiles[key];
  const entry = profileFile.headsets[key];
  if (key === activeProfile && known && entry && (entry.modelId !== "unknown" || identify(name).id === "unknown") &&
    (!via || (entry.via || []).includes(via))) return false;
  profiles.split(profileFile, settings, activeProfile);
  // A new headset of a known model starts from its model's recommended streaming preset (the first one).
  const modelId = identify(name).id;
  const recommended = modelId !== "unknown" ? presetSets.presetsFor(readJson(path.join(ROOT, "presets.json")), modelId)[0] : null;
  const r = profiles.ensureProfile(profileFile, key, { from: activeProfile, modelId, reportedName: name || undefined,
    via: via ? [via] : undefined, preset: recommended ? recommended.settings : undefined });
  const switched = key !== activeProfile;
  const followed = viewedProfile === activeProfile;   // the window showed the active profile: it follows the new one
  activeProfile = key;
  if (followed) viewedProfile = key;
  profileFile.global.lastUsedDeviceId = key;
  settings = withDefaults(profiles.view(profileFile, activeProfile));
  try { saveSettings(); } catch (e) { sessionLog({ kind: "error", where: "saveSettings", message: String(e) }); }
  sessionLog({ kind: "profile", profile: key, created: r.created, switched });
  sendToWindow("newlink:profiles", profilesView());
  if (!switched) return false;
  if (followed) sendToWindow("newlink:settings", viewedSettings());
  syncEngine();
  return true;
}
/** Profile of the headset connected right now (NewLink's headset app), or null. */
function connectedProfile() {
  return service.appHeadset ? activeProfile : null;
}
/** Flat settings of the profile shown in the window. */
function viewedSettings() {
  return viewedProfile === activeProfile ? settings : withDefaults(profiles.view(profileFile, viewedProfile));
}
/** Registered headsets and which profile is active, shown, connected and last used, for the window. */
function profilesView() {
  const f = profileFile || { headsets: {}, profiles: {}, global: {} };
  return {
    active: activeProfile, viewed: viewedProfile, connected: connectedProfile(), lastUsed: f.global.lastUsedDeviceId,
    hasDefault: !!f.profiles[profiles.DEFAULT_PROFILE],
    headsets: profiles.listHeadsets(f).map((h) => ({ id: h.id, modelId: h.modelId, reportedName: h.reportedName, customName: h.customName,
      addedAt: h.addedAt, via: h.via || [], capabilities: h.capabilities || null, capabilitiesAt: h.capabilitiesAt || null,
      pairedSince: (pairedOf(h.id)[0] || {}).since || null })),
  };
}
/** The headsets paired with this PC (src/service/headset-pairing.js), created with the control channel's PC id. */
let pairingStore = null;
function pairing() {
  if (!pairingStore) pairingStore = new PairingStore({ file: path.join(app.getPath("appData"), "NewLink", "pairing.txt"), pcId: loadPcId() });
  return pairingStore;
}
/** Pairing entries whose headset has this profile (the profile key is derived from the headset app's id). */
function pairedOf(profileId) {
  if (!profileFile) return [];
  return pairing().list().filter((e) => profiles.resolve(profileFile, profiles.deviceKey("newlink-app:" + e.id)) === profileId);
}
/** Forgets the pairing of a profile's headset and closes its connection: it must show a code again. */
function unpairProfile(profileId) {
  const gone = pairedOf(profileId);
  for (const e of gone) {
    pairing().remove(e.id);
    if (control) control.disconnect(e.id);
  }
  if (gone.length) sessionLog({ kind: "headset-unpaired", profile: profileId });
  return gone.length > 0;
}
/** What the running NewLink driver and desktop streamer apply live (engine.js writeStreamLive). */
function engineLiveValues() {
  return Object.assign(newlinkStreamSettings(settings.game, RESOLUTIONS),
    newlinkAudioSettings(settings.audio), (({ faceSend, handTracking, handSmoothing, handSeparateRing }) => ({ faceSend, handTracking, handSmoothing, handSeparateRing }))(newlinkTrackingSettings(settings)));
}
/**
 * Installs NewLink's SteamVR driver and writes its settings. SteamVR rewrites its settings when it exits, so this waits
 * until SteamVR is closed (service.enginePending).
 */
// forceNext: NewLink starts SteamVR right after (engine.js, forceNextStart).
// The driver's settings: resolution, bitrate, codec, super resolution and colours from the streaming and video tabs, the
// volumes from the audio tab, face and body tracking from the tracking tab (NEWLINK_KEYS).
function driverValues() {
  const e = settings.engine || {};
  return Object.assign({ refreshRate: e.refreshRate || 90 },
    newlinkStreamSettings(settings.game, RESOLUTIONS), newlinkAudioSettings(settings.audio), newlinkTrackingSettings(settings), {
      // Headset microphone: "" lets the driver find a virtual audio cable, otherwise the device picked by hand.
      micDevice: e.micAuto === false ? (e.micDevice || "off") : "",
    });
}
function syncEngine({ forceNext = false } = {}) {
  // The driver's settings live in NewLink's own file: written at once, SteamVR running or not (the next start reads them).
  const settingsMoved = writeDriverSettings(driverValues());
  if (!settingsMoved) sessionLog({ kind: "error", where: "writeDriverSettings" });
  // Registering the driver touches SteamVR's own files, which it rewrites when it exits: that waits until it is closed.
  if (service.steamvrRunning) { service.enginePending = true; return { ok: false, reason: "steamvr-running" }; }
  service.enginePending = false;
  try {
    const r = applyEngine(true, { source: ENGINE_DRIVER, forceNext, settingsMoved });
    sessionLog(Object.assign({ kind: "engine" }, r));
    return r;
  } catch (err) { return { ok: false, reason: err.message }; }
}
/**
 * Control channel for the NewLink headset app (src/service/headset-control.js): announces this PC so the headset's
 * panel can list it, reconnect to it and start SteamVR.
 */
let control = null;

/**
 * Starts the desktop streamer for the headset at `address` (one at a time). It captures the screen chosen last,
 * sends it with the PC's sound and moves the mouse where the headset points; it ends when the headset leaves desktop
 * mode, and with NewLink. While SteamVR runs, its driver lets go of the headset meanwhile (the stop flag it watches,
 * engine.js setStreamStopped) and takes it back when the desktop ends.
 */
let desktopProc = null;
function startDesktop(address) {
  if (!address || !fs.existsSync(DESKTOP_EXE)) return "unsupported";
  if (desktopProc) return "alreadyRunning";
  const pauseDriver = !!service.steamvrRunning;
  if (pauseDriver) setStreamStopped(true);
  writeStreamLive(engineLiveValues());   // the headset volume, which the streamer reads
  desktopProc = true;   // taken while the driver lets go
  // The headset opens its stream connection when it gets the answer: by then the driver, which checks its stop flag
  // twice a second, must have let go of it, or it would connect first.
  return new Promise((resolve) => setTimeout(() => { runDesktop(address, pauseDriver); resolve("started"); },
    pauseDriver ? 900 : 0));
}
function runDesktop(address, pauseDriver) {
  const e = settings.engine;
  const args = ["--host", address, "--screen", String(Number(e.desktopScreen) || 0), "--parent", String(process.pid)];
  let p;
  try { p = spawn(DESKTOP_EXE, args, { windowsHide: true, stdio: ["ignore", "pipe", "pipe"] }); }
  catch (err) {
    desktopProc = null;
    if (pauseDriver) setStreamStopped(false);
    sessionLog({ kind: "error", where: "desktop", message: String(err && err.message) });
    return;
  }
  desktopProc = p;
  sessionLog({ kind: "desktop", event: "started" });
  let rest = "";
  const onData = (d) => {
    rest += d.toString();
    const lines = rest.split(/\r?\n/);
    rest = lines.pop();
    for (const line of lines) {
      if (!line) continue;
      sessionLog({ kind: "desktop", message: line });
      // Remembers the screen shown, for next time ("desktop: screen 2 of 3, ...").
      const m = /^desktop: screen (\d+) of \d+/.exec(line);
      if (m && Number(m[1]) - 1 !== Number(e.desktopScreen || 0)) {
        e.desktopScreen = Number(m[1]) - 1;
        try { saveSettings(["engine.desktopScreen"]); } catch (_) { /* kept in memory */ }
      }
    }
  };
  p.stdout.on("data", onData);
  p.stderr.on("data", onData);
  p.on("error", (err) => sessionLog({ kind: "error", where: "desktop", message: String(err && err.message) }));
  p.on("exit", (code) => {
    if (desktopProc === p) desktopProc = null;
    if (pauseDriver) setStreamStopped(false);
    sessionLog({ kind: "desktop", event: "ended", code });
  });
}

function controlWanted() { return !service.leaving; }
function syncControl() {
  if (controlWanted() && !control) {
    control = new HeadsetControl({
      pcId: loadPcId(), pairing: pairing(), name: os.hostname(), log: sessionLog,
      // "SteamVR runs" for the headset means a SteamVR whose NewLink driver took the headset.
      flags: () => (service.steamvrRunning && readDriverActive() !== false ? 1 : 0),
      launch: async (target, peer) => {
        if (target === "desktop") return startDesktop(peer && peer.address);
        if (target !== "steamvr") return "unsupported";
        // A SteamVR started without NewLink (its driver stayed out of it): asked from the headset, it is closed and
        // started again as NewLink's.
        const restart = service.steamvrRunning;
        if (restart && readDriverActive() !== false) return "alreadyRunning";
        // NewLink's driver turned off in SteamVR's add-ons: the window says how to turn it back on.
        const driver = readDriverState();
        if (driver && driver !== "on") {
          sessionLog({ kind: "steamvr-start", via: "headset", skipped: "driver-" + driver });
          sendToWindow("newlink:headset", headsetView());
          return "failed";
        }
        // Asked from the headset, where nobody can be asked: through Steam, checking that SteamVR really starts
        // (src/service/steamvr.js, startSteamVRUnattended). SteamVR's own launcher, offline, is the last resort.
        // Answered at once: closing SteamVR and the checks can take up to a minute when Steam has to restart.
        if (restart) sessionLog({ kind: "steamvr-start", via: "headset", restart: "driver-inactive" });
        (restart ? stopSteamVR() : Promise.resolve())
          .then(() => startSteamVRUnattended({ mode: steamvrLaunchMode(), openLink: (u) => shell.openExternal(u), log: sessionLog,
            beforeStart: () => { if (!service.steamvrRunning) syncEngine({ forceNext: true }); } }))
          .then((r) => sessionLog(Object.assign({ kind: "steamvr-start" }, r)))
          .catch((e) => sessionLog({ kind: "error", where: "startSteamVRUnattended", message: String(e && e.message) }));
        return "started";
      },
    });
    // A headset that is not paired asks to pair: the window asks for the code the headset shows.
    control.on("pairing", (p) => {
      service.pairing = p.state === "paired" || p.state === "ended" ? null : p;
      sendToWindow("newlink:pairing", { request: service.pairing, state: p.state, name: p.name });
      if (p.state === "paired") sendToWindow("newlink:profiles", profilesView());
    });
    // The NewLink headset app identifies itself by its own random id (kept by the app); its capabilities come
    // right after, once it proved it is paired. Its profile becomes the active one.
    const keyOf = (h) => profiles.deviceKey("newlink-app:" + h.headsetId);
    control.on("headset", (h) => {
      service.appHeadset = h.connected ? { rawKey: keyOf(h), name: h.name, address: h.address || null, capabilities: null } : null;
      writeSession(service.appHeadset);   // a SteamVR started by hand meanwhile is NewLink's (engine.js writeSession)
      if (h.connected) useHeadsetProfile(keyOf(h), h.name, "app");
      pushSession();
    });
    control.on("capabilities", (c) => {
      const caps = c.capabilities;
      if (service.appHeadset && service.appHeadset.rawKey === keyOf(c)) service.appHeadset.capabilities = caps;
      useHeadsetProfile(keyOf(c), caps.system || caps.model || c.name, "app");
      const key = profiles.resolve(profileFile, keyOf(c));
      // The system name the runtime reports ("PICO 4 Pro HMD") says more than the Android model the app greets with.
      const entry = profileFile.headsets[key];
      const renamed = !!(entry && caps.system && entry.reportedName !== caps.system);
      if (renamed) entry.reportedName = caps.system;
      if (profiles.setCapabilities(profileFile, key, caps) || renamed) {
        try { saveSettings(); } catch (e) { sessionLog({ kind: "error", where: "saveSettings", message: String(e) }); }
      }
      sessionLog({ kind: "headset-capabilities", profile: key, model: caps.model, system: caps.system, runtime: caps.runtime,
        app: caps.appVersion, codecs: caps.codecs, features: caps.features, refreshRates: caps.refreshRates });
      sendToWindow("newlink:headset", headsetView());
      sendToWindow("newlink:profiles", profilesView());
    });
    // Once a second from headset app 0.1.1 on: battery, thermal state, Wi-Fi and the stream as the headset sees it.
    control.on("telemetry", (e) => {
      const h = service.appHeadset;
      if (!h || h.rawKey !== keyOf(e)) return;
      const t = e.telemetry;
      // The window is told only when what it shows changes (stream on or off, battery, charging, heat, Wi-Fi band, signal
      // in 5 dB steps).
      const shown = (x) => x && JSON.stringify([x.streaming, x.battery.percent, x.battery.charging, x.thermalStatus, x.wifi && x.wifi.band,
        x.wifi && x.wifi.rssiDbm !== null ? Math.round(x.wifi.rssiDbm / 5) : null]);
      const changed = shown(h.telemetry) !== shown(t);
      if (!h.telemetry || (t.thermalStatus || 0) !== (h.telemetry.thermalStatus || 0)) {
        sessionLog({ kind: "headset-telemetry", battery: t.battery.percent, charging: t.battery.charging, thermal: t.thermalStatus,
          wifiMhz: t.wifi && t.wifi.mhz, rssi: t.wifi && t.wifi.rssiDbm });
      }
      h.telemetry = t;
      h.telemetryAt = Date.now();
      try {
        const caps = h.capabilities || {};
        logger.writeHeadsetTelemetry(t, caps.system || caps.model || h.name);
      } catch (err) { sessionLog({ kind: "error", where: "writeHeadsetTelemetry", message: String(err) }); }
      if (changed) sendToWindow("newlink:headset", headsetView());
    });
    control.start();
    sessionLog({ kind: "control", running: true });
  } else if (!controlWanted() && control) {
    control.stop();
    control = null;
    service.appHeadset = null;
    writeSession(null);
    service.pairing = null;
    sessionLog({ kind: "control", running: false });
  }
}
function setPath(obj, dotted, value) {
  const keys = dotted.split(".");
  let o = obj;
  for (const k of keys.slice(0, -1)) o = o[k] = (o[k] && typeof o[k] === "object") ? o[k] : {};
  o[keys[keys.length - 1]] = value;
}

// ------------------------------------------------------------------ system state (read only)
function run(file, args, timeoutMs = 15000) {
  return new Promise((resolve) => execFile(file, args, { windowsHide: true, timeout: timeoutMs, maxBuffer: 4 << 20 },
    (err, stdout) => resolve(err ? "" : String(stdout))));
}
/**
 * Audio devices for the headset microphone. `outputs`: active Windows output devices, named
 * as the driver names them ("Speakers (Realtek(R) Audio)"), for the manual choice. `cable`: the virtual audio cable
 * the driver picks by itself (VB-Audio Virtual Cable first, then Virtual Audio Cable), with `mic`, the recording
 * device apps should then choose. Read from the registry; cached 10 s.
 */
const AUDIO_DEVICES_SCRIPT = [
  "[Console]::OutputEncoding = [Text.Encoding]::UTF8",
  "foreach ($kind in 'Render', 'Capture') {",
  "  Get-ChildItem \"HKLM:\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\$kind\" | ForEach-Object {",
  "    if ((Get-ItemProperty $_.PSPath).DeviceState -eq 1) {",
  "      $p = Get-ItemProperty (Join-Path $_.PSPath 'Properties')",
  "      $kind.Substring(0, 1) + '|' + $p.'{a45c254e-df1c-4efd-8020-67d146a850e0},2' + ' (' + $p.'{b3f8fa53-0004-438e-9003-51a46e139bfc},6' + ')'",
  "    }",
  "  }",
  "}",
].join("\n");
let audioCache = { at: 0, value: null };
async function audioDevices() {
  if (audioCache.value && Date.now() - audioCache.at < 10000) return audioCache.value;
  const out = await run("powershell.exe", ["-NoProfile", "-NonInteractive", "-Command", AUDIO_DEVICES_SCRIPT]);
  const lines = out.split(/\r?\n/).map((s) => s.trim()).filter(Boolean);
  const list = (k) => lines.filter((l) => l.startsWith(k + "|")).map((l) => l.slice(2));
  const outputs = list("R").sort((a, b) => a.localeCompare(b));
  const inputs = list("C");
  const vb = outputs.some((n) => /VB-Audio Virtual Cable/i.test(n));
  const vac = outputs.find((n) => /Virtual Audio Cable/i.test(n) && !/VB-Audio/i.test(n));
  const value = { outputs, cable: null };
  if (vb) Object.assign(value, { cable: "VB-Audio Virtual Cable", mic: inputs.find((n) => /^CABLE Output.*VB-Audio Virtual Cable/i.test(n)) || "CABLE Output (VB-Audio Virtual Cable)" });
  else if (vac) Object.assign(value, { cable: "Virtual Audio Cable", mic: inputs.find((n) => n === vac) || vac });
  audioCache = { at: Date.now(), value };
  return value;
}
/** The outputs the NewLink driver sends to the headset right now (StreamServer::WriteAudioSources); [] if none. */
function audioSources() {
  if (!service.steamvrRunning) return [];
  try {
    return fs.readFileSync(path.join(process.env.LOCALAPPDATA || "", "NewLink", "audio-sources.txt"), "utf8")
      .split(/\r?\n/).map((l) => l.trim()).filter(Boolean);
  } catch (_) { return []; }
}
async function processes() {
  const out = await run("tasklist", ["/FO", "CSV", "/NH"]);
  return new Set(out.split(/\r?\n/).map((l) => (l.split('","')[0] || "").replace(/^"/, "").toLowerCase()).filter(Boolean));
}
/** Name of the headset whose profile is in use, as it last reported itself (shown while it is offline). */
function lastHeadsetName() {
  const e = profileFile && profileFile.headsets[activeProfile];
  return e ? e.customName || e.reportedName || null : null;
}

// ------------------------------------------------------------------ state of the session
const service = { win: null, appHeadset: null };

function sendToWindow(channel, data) { if (service.win && !service.win.isDestroyed()) service.win.webContents.send(channel, data); }

/** NewLink's session log (what happened, errors; never identifiers), kept small: %APPDATA%\NewLink\logs\session.log. */
const SESSION_LOG = path.join(app.getPath("userData"), "logs", "session.log");
function sessionLog(entry) {
  try {
    fs.mkdirSync(path.dirname(SESSION_LOG), { recursive: true });
    if (fs.existsSync(SESSION_LOG) && fs.statSync(SESSION_LOG).size > 2 << 20) fs.renameSync(SESSION_LOG, SESSION_LOG + ".old");
    fs.appendFileSync(SESSION_LOG, new Date().toISOString() + " " + JSON.stringify(entry) + "\n");
  } catch (_) { /* logging must never break the session */ }
}

/** Follows SteamVR and the logger (running or not), applies the driver once SteamVR closes, runs the control channel. */
async function superviseService() {
  const p = await processes();
  const vrWas = service.steamvrRunning;
  service.steamvrRunning = p.has("vrserver.exe");
  const loggerWas = service.loggerRunning;
  service.loggerRunning = loggerProcessIn(p);
  if (loggerWas !== service.loggerRunning) sendToWindow("newlink:logger", loggerState());
  if (service.leaving) return;
  if (service.enginePending && !service.steamvrRunning) syncEngine();
  syncControl();
  writeSession(service.appHeadset);   // kept fresh while the headset stays connected
  if (vrWas !== service.steamvrRunning) pushSession();
  followHeadsetAudio();
  // The outputs the driver sends to the headset (audio tab, "sent now"): they appear after NewLink's window opened.
  const capturing = audioSources();
  if (JSON.stringify(capturing) !== JSON.stringify(service.capturing || [])) {
    service.capturing = capturing;
    sendToWindow("newlink:audio-sources", capturing);
  }
}

/**
 * The headset volume and microphone changed in the headset's game menu (the driver writes them, readHeadsetAudio)
 * become the audio tab's settings, so the app and the headset show the same. Read when the file changes.
 */
function followHeadsetAudio() {
  const h = readHeadsetAudio();
  const at = h ? h.at : 0;   // no file yet: the first change made in the headset creates it, and counts
  const first = service.headsetAudioAt === undefined;
  if (at === service.headsetAudioAt) return;
  service.headsetAudioAt = at;
  if (first || !h) return;   // a change from before NewLink started
  const a = settings.audio || (settings.audio = {});
  if (a.headsetVolume === h.volume && (a.micEnabled !== false) === h.mic) return;
  a.headsetVolume = h.volume;
  a.micEnabled = h.mic;
  try { saveSettings(["audio.headsetVolume", "audio.micEnabled"]); } catch (e) { sessionLog({ kind: "error", where: "saveSettings", message: String(e) }); }
  writeDriverSettings(driverValues());   // the next SteamVR start keeps them
  writeStreamLive(engineLiveValues());   // the driver already has them: nothing goes back to the headset
  sessionLog({ kind: "headset-audio", volume: h.volume, mic: h.mic });
  if (viewedProfile === activeProfile) sendToWindow("newlink:settings", viewedSettings());
}

/** The NewLink headset app's last telemetry, while it is fresh (it comes once a second). */
function appTelemetry() {
  const h = service.appHeadset;
  return h && h.telemetry && Date.now() - h.telemetryAt < 5000 ? h.telemetry : null;
}

function headsetView() {
  const h = service.appHeadset;
  const tl = appTelemetry();
  const name = h ? (h.capabilities && h.capabilities.system) || h.name : lastHeadsetName();
  const streaming = !!(h && service.steamvrRunning && tl && tl.streaming);
  return {
    name, model: identify(name).id, live: !!h, connection: null,
    // From the NewLink headset app (standard Android APIs, any brand).
    battery: tl ? tl.battery.percent : undefined,
    charging: tl ? !!tl.battery.charging : undefined,
    telemetry: tl,
    steamvr: service.steamvrRunning ? "running" : "stopped", streaming, desktop: !!(h && desktopProc && !streaming),
    // Whether SteamVR loads NewLink's driver ("on", "off" in its add-ons, "safe-mode"; null without SteamVR).
    driver: readDriverState(),
    // Profile in use, and what its headset reported (live from the NewLink headset app, else the last report kept).
    profile: activeProfile,
    appConnected: !!h,
    capabilities: (h && h.capabilities) || ((profileFile && profileFile.headsets[activeProfile]) || {}).capabilities || null,
  };
}

/** The facts the Diagnostics tab and the report are made from (src/service/diagnostics.js, collect). */
async function diagnosticFacts() {
  const h = service.appHeadset;
  let driverLive = null;
  try { driverLive = JSON.parse(fs.readFileSync(path.join(process.env.LOCALAPPDATA || "", "NewLink", "driver-live.json"), "utf8")); } catch (_) { /* none yet */ }
  let streamSettings = null;
  try { streamSettings = parseKeyValues(fs.readFileSync(driverSettingsFile(), "utf8")); } catch (_) { /* never applied */ }
  // The headset's capabilities: live from the NewLink headset app, else the last ones its profile kept.
  const caps = (h && h.capabilities) || ((profileFile && profileFile.headsets[activeProfile]) || {}).capabilities || null;
  return diagnostics.collect({
    run, processes: await processes(),
    steamvr: { installed: !!vrStartup(), running: !!service.steamvrRunning, driver: readDriverState(),
      driverActive: service.steamvrRunning ? readDriverActive() : null },
    driverLive,
    headset: h || caps ? { name: h ? h.name : null, connected: !!h, appVersion: (caps || {}).appVersion || null, telemetry: appTelemetry(),
      capabilities: caps ? { model: caps.model, system: caps.system, runtime: caps.runtime, codecs: caps.codecs, features: caps.features,
        refreshRates: caps.refreshRates } : null } : null,
    streamSettings,
    steamvrInfo: steamvrPaths() ? diagnostics.steamvrInfo(steamvrPaths()) : null,
    crashes: crashDumps(),
  });
}
/** SteamVR's folder and its settings folder, from openvrpaths.vrpath; null when unknown. */
function steamvrPaths() {
  try {
    const vp = JSON.parse(fs.readFileSync(path.join(process.env.LOCALAPPDATA || "", "openvr", "openvrpaths.vrpath"), "utf8"));
    return vp.runtime && vp.runtime[0] && vp.config && vp.config[0] ? { runtime: vp.runtime[0], config: vp.config[0] } : null;
  } catch (_) { return null; }
}
/** NewLink's own crash dumps (Electron's crash reporter): how many, and the last one's date. */
function crashDumps() {
  const found = [];
  const walk = (dir, depth) => {
    let list = [];
    try { list = fs.readdirSync(dir, { withFileTypes: true }); } catch (_) { return; }
    for (const e of list) {
      const p = path.join(dir, e.name);
      if (e.isDirectory() && depth < 3) walk(p, depth + 1);
      else if (e.name.endsWith(".dmp")) { try { found.push(fs.statSync(p).mtime); } catch (_) { /* gone */ } }
    }
  };
  walk(path.join(app.getPath("userData"), "logs", "crash"), 0);
  walk(app.getPath("crashDumps"), 0);
  found.sort((a, b) => b - a);
  return { count: found.length, last: found[0] ? found[0].toISOString() : null };
}
/** SteamVR's vrserver.txt, from the log folder OpenVR lists; null when unknown. */
function steamvrLog() {
  try {
    const vp = JSON.parse(fs.readFileSync(path.join(process.env.LOCALAPPDATA || "", "openvr", "openvrpaths.vrpath"), "utf8"));
    const dir = (vp.log || [])[0];
    return dir ? path.join(dir, "vrserver.txt") : null;
  } catch (_) { return null; }
}

/** Closes SteamVR as its own window would (forced after 10 s), which ends the stream. */
async function stopSteamVR() {
  // NewLink's driver closes SteamVR properly (VREvent_DriverRequestedQuit). A SteamVR without it, or one that does not
  // close within 10 s, is closed by its window, then forced: vrserver.exe has no window, so a plain taskkill would not
  // end it while a headset streams.
  const graceful = readDriverActive() === true && requestSteamVRQuit();
  if (!graceful) await run("taskkill", ["/IM", "vrmonitor.exe"]);
  for (let i = 0; i < 40; i++) {
    if (!(await processes()).has("vrserver.exe")) break;
    if (i === 20) {
      if (graceful) await run("taskkill", ["/IM", "vrmonitor.exe"]);
      await run("taskkill", ["/F", "/IM", "vrserver.exe"]);
    }
    await new Promise((r) => setTimeout(r, 500));
  }
  sessionLog({ kind: "steamvr-stop", via: graceful ? "driver" : "taskkill" });
  service.steamvrRunning = false;
}

/** Closes SteamVR and starts it again; the headset must be connected. */
async function restartSteamVR() {
  await stopSteamVR();
  return launchSteamVRNow();
}

function pushSession() {
  sendToWindow("newlink:headset", headsetView());
  sendToWindow("newlink:profiles", profilesView());
  // Home tiles: while the headset app is connected (its telemetry, a ping and the GPU load).
  if (service.appHeadset) live.start();
  else if (live.timer) { live.stop(); sendToWindow("newlink:stats", Object.assign({}, live.stats)); }
}

// ------------------------------------------------------------------ start with Windows
// An entry in Windows' startup apps (HKCU ...\CurrentVersion\Run, value "NewLink"), set from Settings, General or the
// getting-started guide. Windows starts NewLink with --startup: the window opens minimised in the taskbar. The
// uninstaller removes the entry (package\NewLink.iss).
const STARTUP_ARG = "--startup";
const startedAtLogin = process.argv.includes(STARTUP_ARG);
const loginItem = () => ({ path: process.execPath, args: [STARTUP_ARG], name: APP_INFO.name });
function startWithWindows() {
  try {
    const s = app.getLoginItemSettings(loginItem());
    // Turned off in Task Manager's startup apps: the entry stays but Windows does not run it.
    return !!(s.executableWillLaunchAtLogin !== undefined ? s.executableWillLaunchAtLogin : s.openAtLogin);
  } catch (_) { return false; }
}

// ------------------------------------------------------------------ IPC (the only door between the page and the system)
function registerIpc(win) {
  ipcMain.handle("newlink:get-state", async () => ({
    app: { version: APP_INFO.version, startWithWindows: startWithWindows() },
    settings: viewedSettings(), profiles: profilesView(), headset: headsetView(), stats: Object.assign({}, live.stats),
    pairing: service.pairing || null,
    logger: loggerState(), vrcft: vrcftView(), audio: Object.assign({ capturing: audioSources() }, await audioDevices()),
  }));
  ipcMain.handle("newlink:start-with-windows", async (_e, on) => {
    try { app.setLoginItemSettings(Object.assign(loginItem(), { openAtLogin: !!on, enabled: !!on })); }
    catch (e) { sessionLog({ kind: "error", where: "start-with-windows", message: String(e) }); }
    const enabled = startWithWindows();
    sessionLog({ kind: "start-with-windows", wanted: !!on, enabled });
    return { ok: enabled === !!on, enabled };
  });
  // NewLink's VRCFaceTracking module: copied into VRCFaceTracking's module folder on request.
  ipcMain.handle("newlink:install-vrcft", async () => {
    const r = vrcft.install({ root: ROOT, appData: app.getPath("appData") });
    sessionLog({ kind: "vrcft-install", ok: r.ok, reason: r.reason });
    return Object.assign(r, { vrcft: vrcftView() });
  });
  ipcMain.handle("newlink:set-settings", async (_e, changes) => {
    if (!changes || typeof changes !== "object") return { applied: false, saved: false };
    const before = driverValues();   // what the running driver has: only what changes may need a SteamVR restart
    // Another headset's profile is shown: its own settings change in the file only, the session keeps the active ones.
    const elsewhere = viewedProfile !== activeProfile;
    const forActive = {};
    for (const [k, v] of Object.entries(changes)) {
      if (!/^[A-Za-z0-9_.]+$/.test(k) || k.split(".").some((p) => p === "__proto__" || p === "constructor" || p === "prototype")) continue;
      if (elsewhere && profiles.PROFILE_KEYS.includes(k.split(".")[0])) setPath(profileFile.profiles[viewedProfile], k, v);
      else { setPath(settings, k, v); forActive[k] = v; }
    }
    try { saveSettings(Object.keys(changes)); } catch (e) { sessionLog({ kind: "error", where: "saveSettings", message: String(e) }); throw e; }
    if (elsewhere) {
      if (!Object.keys(forActive).length) return { applied: false, saved: true, reason: "other-profile" };
      changes = forActive;
    }
    if ("logger.sampleSec" in changes) settings.logger.sampleSec = LoggerControl.sampleSec(settings.logger.sampleSec);
    if ("logger.enabled" in changes || "logger.sampleSec" in changes) {
      await syncLogger();
      if (Object.keys(changes).every((k) => k.startsWith("logger."))) return { applied: true, saved: true };   // nothing for the headset
    }
    // The NewLink driver reads its settings when SteamVR starts.
    const forEngine = (k) => k.startsWith("engine.") || NEWLINK_KEYS.some((n) => k === n || k.startsWith(n + "."));
    if (!Object.keys(changes).some(forEngine)) return { applied: true, saved: true };   // used by this app only
    const r = syncEngine();
    // The volumes also reach a desktop streamer that runs without SteamVR.
    writeStreamLive(engineLiveValues());
    superviseService().catch(() => {});
    // SteamVR is running: the driver values that changed and that it applies live (colours, sharpening, bitrate, encoded
    // size, volumes...: LIVE_DRIVER_KEYS) apply now through its live file, the others at its restart (restartFor: e.g.
    // eyeSize, the render resolution). A value set again unchanged (a preset's resolution) needs nothing.
    if (r.reason === "steamvr-running") {
      const after = driverValues();
      const restartFor = Object.keys(after).filter((k) => !LIVE_DRIVER_KEYS.includes(k) && k !== "audioDevice" &&
        JSON.stringify(after[k]) !== JSON.stringify(before[k]));
      return restartFor.length ? { applied: false, saved: true, savedRestartSteamVR: true, restartFor } : { applied: true, saved: true };
    }
    return { applied: r.ok, saved: true, reason: r.ok ? undefined : r.reason };
  });
  // Headset profiles (src/config/profiles.js): which one the window shows, the user's names, merging and forgetting.
  const profilesReply = () => ({ profiles: profilesView(), settings: viewedSettings() });
  ipcMain.handle("newlink:title-bar", (_e, symbolColor) => {
    if (typeof symbolColor === "string" && /^#[0-9a-f]{6}$/i.test(symbolColor))
      try { win.setTitleBarOverlay({ color: "#00000000", symbolColor, height: 36 }); } catch (_) { /* not supported */ }
  });
  ipcMain.handle("newlink:view-profile", (_e, id) => {
    if (typeof id === "string" && profileFile.profiles[id]) viewedProfile = id;
    return profilesReply();
  });
  ipcMain.handle("newlink:rename-headset", (_e, a) => {
    const name = profiles.rename(profileFile, a && a.id, a && a.name);
    saveSettings(["headsets.customName"]);
    sessionLog({ kind: "headset-renamed", profile: a.id });
    return Object.assign(profilesReply(), { name });
  });
  ipcMain.handle("newlink:merge-headsets", async (_e, a) => {
    const from = a && a.from, into = a && a.into;
    profiles.split(profileFile, settings, activeProfile);
    profiles.merge(profileFile, from, into);
    const switched = activeProfile === from;
    if (switched) activeProfile = into;
    if (viewedProfile === from) viewedProfile = into;
    settings = withDefaults(profiles.view(profileFile, activeProfile));
    saveSettings(["headsets.merge"]);
    sessionLog({ kind: "headsets-merged", from, into });
    // The profile in use was merged into another: its kept settings now apply, as when another headset connects.
    if (switched) syncEngine();
    return profilesReply();
  });
  // The code the headset shows, typed by the user (src/service/headset-control.js, enterCode).
  ipcMain.handle("newlink:pair-code", (_e, code) => ({ ok: !!(control && control.enterCode(code)) }));
  // "Forget the headset": its pairing only (the settings stay); it shows a code again the next time it connects.
  ipcMain.handle("newlink:unpair-headset", (_e, id) => {
    const ok = typeof id === "string" && unpairProfile(id);
    return Object.assign(profilesReply(), { ok });
  });
  ipcMain.handle("newlink:forget-headset", (_e, id) => {
    if (id === activeProfile) throw new Error("active");
    unpairProfile(id);
    profiles.split(profileFile, settings, activeProfile);
    profiles.forget(profileFile, id);
    if (viewedProfile === id || !profileFile.profiles[viewedProfile]) viewedProfile = activeProfile;
    saveSettings(["headsets.forget"]);
    sessionLog({ kind: "headset-forgotten", profile: id });
    return profilesReply();
  });
  ipcMain.handle("newlink:check-update", (_e, opts) =>
    checkForUpdate({ current: APP_INFO.version, repository: APP_INFO.repository, includePrereleases: !!(opts && opts.includePrereleases) }));
  ipcMain.handle("newlink:open-viewer", () => logger.openViewer());
  // The recorded sessions in Explorer (created when empty, so the button always opens something).
  ipcMain.handle("newlink:open-sessions-folder", async () => {
    const dir = logger.sessionsDir();
    try { fs.mkdirSync(dir, { recursive: true }); } catch (_) { /* openPath reports it */ }
    const error = await shell.openPath(dir);
    if (error) sessionLog({ kind: "error", where: "open-sessions-folder", message: error });
    return { opened: !error };
  });
  // Performance tab: the last analysis of this PC, and a new one on request (about a minute and a half, no headset).
  ipcMain.handle("newlink:performance", () => ({
    analysis: performance.load(performance.analysisFile(app.getPath("appData"))),
    available: fs.existsSync(ANALYZER_EXE), running: analysisRunning,
  }));
  ipcMain.handle("newlink:performance-run", async () => {
    if (analysisRunning) return { ok: false, reason: "running" };
    // The stream (SteamVR with NewLink's driver, or the desktop mode) uses the same hardware encoder: measured
    // together, the results would be wrong.
    service.steamvrRunning = (await processes()).has("vrserver.exe");
    if (service.steamvrRunning) return { ok: false, reason: "steamvr" };
    if (desktopProc) return { ok: false, reason: "desktop" };
    analysisRunning = true;
    sessionLog({ kind: "performance-start" });
    try {
      const analysis = await performance.run({ exe: ANALYZER_EXE, file: performance.analysisFile(app.getPath("appData")),
        onProgress: (p) => sendToWindow("newlink:performance-progress", p) });
      sessionLog({ kind: "performance-done", seconds: analysis.seconds });
      return { ok: true, analysis };
    } catch (e) {
      sessionLog({ kind: "error", where: "performance", message: String(e.message || e) });
      return { ok: false, reason: "failed", message: String(e.message || e) };
    } finally { analysisRunning = false; }
  });
  // Diagnostics tab: a read-only check of this PC (src/service/diagnostics.js), and a report to attach to an issue.
  ipcMain.handle("newlink:diagnostics", async () => {
    const facts = await diagnosticFacts();
    return { facts, findings: diagnostics.checks(facts) };   // the window hides the ones the user chose to ignore
  });
  ipcMain.handle("newlink:diagnostics-report", async () => {
    const facts = await diagnosticFacts();
    const findings = diagnostics.checks(facts, []);
    const en = readJson(path.join(ROOT, "locales", "en.json")) || {};
    const vrserver = steamvrLog();
    const logs = diagnostics.reportLogs({
      session: diagnostics.tail(SESSION_LOG, 256 << 10),
      vrserver: vrserver ? diagnostics.tail(vrserver, 4 << 20) : "",
      previous: vrserver ? diagnostics.tail(path.join(path.dirname(vrserver), "vrserver.previous.txt"), 2 << 20) : "",
    });
    const text = diagnostics.report(facts, findings, { app: APP_INFO, en: en.strings || en, logs });
    const file = path.join(app.getPath("userData"), "logs", "newlink-report-" + new Date().toISOString().replace(/[:.]/g, "-") + ".txt");
    fs.mkdirSync(path.dirname(file), { recursive: true });
    fs.writeFileSync(file, text);
    shell.showItemInFolder(file);
    return { ok: true, file };
  });
  ipcMain.handle("newlink:open-external", (_e, target) => {
    const repo = "https://github.com/" + APP_INFO.repository;
    if (target === "vb-cable") { shell.openExternal("https://vb-audio.com/Cable/"); return { opened: true }; }
    const url = target === "issues" ? repo + "/issues" : String(target || "");
    if (!url.startsWith("https://github.com/")) return { opened: false };   // only GitHub links (and VB-CABLE's page)
    shell.openExternal(url);
    return { opened: true };
  });
  ipcMain.handle("newlink:launch-steamvr", async (_e, opts) => {
    if (service.steamvrRunning) return Object.assign({ restarted: true }, await restartSteamVR());
    return launchSteamVRNow({ restartSteam: !!(opts && opts.restartSteam) });
  });
  // Answer to the close dialog: "all" also stops the stream to the headset; "app" leaves the stream running in SteamVR's
  // NewLink driver; "restart" is "app" and NewLink opens again (to pick up changed files).
  ipcMain.handle("newlink:close-app", async (_e, choice) => {
    if (choice !== "all" && choice !== "app" && choice !== "restart") return { ok: false };
    sessionLog({ kind: "close", choice });
    // "all": NewLink and the stream to the headset stop, SteamVR stays open (NewLink can be started again).
    if (choice === "all") setStreamStopped(true);
    if (choice === "restart") app.relaunch({ args: process.argv.slice(1).filter((a) => a !== "--relaunched" && a !== STARTUP_ARG).concat("--relaunched") });
    closeAnswered = true;
    app.quit();
    return { ok: true };
  });
  const timer = setInterval(() => superviseService().catch(() => {}), 4000);
  // The headset menu's volume and microphone reach the audio tab within a second.
  const audioTimer = setInterval(() => { try { followHeadsetAudio(); } catch (_) { /* next second */ } }, 1000);
  win.on("closed", () => { clearInterval(timer); clearInterval(audioTimer); });
}

function loggerState() {
  // Until the logger moves them, sessions recorded under its previous name stay in the old folder.
  const dir = [logger.sessionsDir(), path.join(process.env.LOCALAPPDATA || "", "VRSessionLogger", "sessions")]
    .find((d) => fs.existsSync(d)) || logger.sessionsDir();
  const sessions = LoggerControl.listSessions(dir);
  const last = sessions.length ? readJson(path.join(sessions[sessions.length - 1].dir, "session.json")) : null;
  return {
    running: !!service.loggerRunning, enabled: !!(settings && settings.logger && settings.logger.enabled),
    available: !!logger.exe(), sessions: sessions.length,
    lastSession: last ? { durationMin: last.duration_s ? Math.round(last.duration_s / 60) : undefined,
      freezes: (last.counts || {}).freeze_suspects, crashes: (last.counts || {}).process_crashes } : undefined,
  };
}

// ------------------------------------------------------------------ window and lifecycle
let gotLock = app.requestSingleInstanceLock();
// Restarted from the close dialog: the instance that restarted this one may still be closing, wait for it (10 s at most).
if (!gotLock && process.argv.includes("--relaunched")) {
  const until = Date.now() + 10000, pause = new Int32Array(new SharedArrayBuffer(4));
  while (!gotLock && Date.now() < until) { Atomics.wait(pause, 0, 0, 200); gotLock = app.requestSingleInstanceLock(); }
}
if (!gotLock) app.quit();
app.whenReady().then(() => {
  protocol.handle("newlink", (req) => {
    const u = new URL(req.url);
    const file = path.normalize(path.join(ROOT, decodeURIComponent(u.pathname)));
    if (!file.startsWith(ROOT + path.sep)) return new Response("forbidden", { status: 403 });
    return net.fetch(pathToFileURL(file).toString());
  });
  setStreamStopped(false);   // a stream stopped by "close everything" comes back with NewLink
  settings = loadSettings();
  try { saveSettings(); } catch (e) { sessionLog({ kind: "error", where: "saveSettings", message: String(e) }); /* keep the settings in memory */ }
  try { if (removeOldFingersDriver()) sessionLog({ kind: "old-fingers-driver-removed" }); } catch (_) { /* next start */ }
  syncLogger();
  processes().then((p) => { service.steamvrRunning = p.has("vrserver.exe"); syncEngine(); }).catch(() => {});
  const win = new BrowserWindow({
    width: 1200, height: 820, minWidth: 820, minHeight: 600, title: APP_INFO.name, backgroundColor: "#eef1fb",
    autoHideMenuBar: true, icon: path.join(ROOT, "assets", "newlink.ico"),
    // No Windows title bar: the page draws to the top edge (its .titlebar strip moves the window) and Windows keeps its
    // own minimise, maximise and close buttons over it, coloured for the theme (newlink:title-bar).
    titleBarStyle: "hidden", titleBarOverlay: { color: "#00000000", symbolColor: "#191b2e", height: 36 },
    webPreferences: { preload: path.join(__dirname, "preload.js"), contextIsolation: true, sandbox: true, nodeIntegration: false },
  });
  service.win = win;
  if (startedAtLogin) win.minimize();   // started by Windows: in the taskbar, out of the way
  win.webContents.setWindowOpenHandler(() => ({ action: "deny" }));
  win.webContents.on("will-navigate", (e, url) => { if (!url.startsWith("newlink://")) e.preventDefault(); });
  registerIpc(win);
  win.loadURL("newlink://app/app/ui/index.html");
  superviseService().catch(() => {});
  // Closing the window asks first: close or restart NewLink and, while SteamVR streams through NewLink's driver
  // (which goes on without this app), whether to stop the stream too.
  win.on("close", (e) => {
    if (quitting || closeAnswered) return;
    e.preventDefault();
    if (win.isMinimized()) win.restore();
    win.focus();
    sendToWindow("newlink:close-request", { streaming: closeWanted() });
  });
  app.on("second-instance", () => { if (win.isMinimized()) win.restore(); win.focus(); });
});

let quitting = false;
let closeAnswered = false;
// Only a SteamVR whose headset NewLink's driver took streams through NewLink: one started by Quest Link, Virtual Desktop
// or another streaming app (NewLink's driver loaded but inactive) gets the plain close or restart choice.
function closeWanted() { return !!service.steamvrRunning && readDriverActive() === true; }
app.on("before-quit", (e) => {
  if (quitting) return;
  e.preventDefault();
  quitting = true;
  if (control) { control.stop(); control = null; }
  writeSession(null);
  // The logger closes its current session before exiting; only stopped if NewLink started it.
  Promise.allSettled([logger.stop()]).finally(() => app.quit());
});
app.on("window-all-closed", () => app.quit());
