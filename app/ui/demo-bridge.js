// Demo backend for the interface: used only when the app's preload has not provided window.newlink (opening the page in
// a browser to work on the design). It keeps settings in memory (and in localStorage when allowed) and simulates a
// connected headset and live statistics. Nothing is sent anywhere.
"use strict";
(function () {
  if (window.newlink) return;
  const KEY = "newlink.demo.settings";
  const DEFAULTS = {
    game: {
      resolution: "hd", bitrate: { smooth: 20, sd: 60, hd: 150, ultra: 150, uhd: 150, uhdplus: 150 }, codec: "hevc",
      sharpenRate: 50, colorMode: "hsv1_4", handTracking: true, adaptiveBitrate: true,
    },
    lab: { faceTrackingMode: 4, bodyTracking: false },
    bodyPoints: { waist: true, chest: true, hips: false, knees: true, ankles: true, shoulders: false, elbows: false, wrists: false },
    audio: { source: "auto", headsetVolume: 100, micVolume: 100, micDenoise: true },
    general: {},
    engine: { micAuto: true, micDevice: "" },
    steamvr: { launchMode: "steam", autoRestartSteam: false },
    logger: { enabled: false, sampleSec: 1 },
    ui: { guide: "pending" },   // as on a fresh install: the getting-started guide opens (src/config/guide.js)
  };
  let settings;
  try { settings = JSON.parse(localStorage.getItem(KEY)) || null; } catch (_) { settings = null; }
  if (!settings) settings = JSON.parse(JSON.stringify(DEFAULTS));
  const save = () => { try { localStorage.setItem(KEY, JSON.stringify(settings)); } catch (_) { /* private mode */ } };

  const listeners = {};
  const emit = (ev, data) => (listeners[ev] || []).forEach((cb) => cb(data));
  let demoName = "PICO 4 Pro";
  try { demoName = localStorage.getItem("newlink.demo.headset") || demoName; } catch (_) { /* private mode */ }
  const demoAnalysis = {"version":1,"date":"2026-12-02T12:00:00Z","seconds":81.5,"bitrateMbps":150,"system":{"cpu":"AMD Ryzen 9 7945HX","memoryGB":32,"gpus":[{"name":"NVIDIA GeForce RTX 4070 Laptop GPU","vramMB":7948,"driver":"32.0.16.2140","tested":true}]},"encoders":{"hevc":"NVIDIA HEVC Encoder MFT","h264":"NVIDIA H.264 Encoder MFT","av1":"NVIDIA AV1 Encoder MFT","hevc10bitP010":"ok"},"runs":[{"size":1408,"fps":72,"ok":true,"busyP99Ms":9.91},{"size":1568,"fps":72,"ok":true,"busyP99Ms":10.08},{"size":1792,"fps":72,"ok":true,"busyP99Ms":10.22},{"size":2096,"fps":72,"ok":true,"busyP99Ms":9.99},{"size":2208,"fps":72,"ok":true,"busyP99Ms":10.12},{"size":1408,"fps":90,"ok":true,"busyP99Ms":7.9},{"size":1568,"fps":90,"ok":true,"busyP99Ms":8.55},{"size":1792,"fps":90,"ok":true,"busyP99Ms":8.45},{"size":2096,"fps":90,"ok":true,"busyP99Ms":9.36},{"size":2208,"fps":90,"ok":true,"busyP99Ms":10.09},{"size":1408,"fps":120,"ok":true,"busyP99Ms":6.17},{"size":1568,"fps":120,"ok":true,"busyP99Ms":6.43},{"size":1792,"fps":120,"ok":true,"busyP99Ms":6.91},{"size":2096,"fps":120,"ok":false,"busyP99Ms":8.84},{"size":2208,"fps":120,"ok":false,"error":"skipped (a smaller size already failed)"}],"quality":[{"size":1408,"psnr":45.69,"psnrDark":49.3},{"size":1568,"psnr":43.96,"psnrDark":48.86},{"size":1792,"psnr":42.66,"psnrDark":48.28},{"size":2096,"psnr":40.05,"psnrDark":47.69},{"size":2208,"psnr":39.45,"psnrDark":47.84}]};
  const headset = { name: demoName, live: true, connection: null, battery: 82, charging: true, steamvr: "running", streaming: true, appConnected: true,
    telemetry: { battery: { percent: 82, charging: true, tempC: 31.5 }, thermalStatus: 1, wifi: { mhz: 5180, band: "5 GHz", rssiDbm: -52, txMbps: 1201, rxMbps: 864 } } };
  const stats = { fps: 89.6, latencyMs: 31, bitrateMbps: 104, gpu: 62 };
  const walk = (v, step, lo, hi) => Math.min(hi, Math.max(lo, v + (Math.random() - 0.5) * step));

  setInterval(() => {
    if (!headset.streaming) return;
    stats.fps = walk(stats.fps, 3, 72, 90);
    stats.latencyMs = walk(stats.latencyMs, 3, 24, 42);
    stats.bitrateMbps = walk(stats.bitrateMbps, 9, 80, Math.min(140, settings.game.bitrate[settings.game.resolution] || 150));
    stats.gpu = Math.round(walk(stats.gpu, 4, 45, 85));
    emit("stats", Object.assign({}, stats));
  }, 1000);

  const setPath = (obj, dotted, value) => {
    const keys = dotted.split(".");
    let o = obj;
    for (const k of keys.slice(0, -1)) o = o[k] = (o[k] && typeof o[k] === "object") ? o[k] : {};
    o[keys[keys.length - 1]] = value;
  };
  const delay = (ms) => new Promise((r) => setTimeout(r, ms));
  // Two entries for one PICO 4 Pro (one kept from an older NewLink version) and an offline PICO 4: the real app
  // keeps one profile per headset (src/config/profiles.js); here the other profiles share the demo settings.
  const profiles = {
    active: "hs-00000000000000a1", viewed: "hs-00000000000000a1", connected: "hs-00000000000000a1", lastUsed: "hs-00000000000000a1", hasDefault: false,
    headsets: [
      { id: "hs-00000000000000a1", modelId: "pico4pro", reportedName: "PICO 4 Pro HMD", customName: null, via: ["app"],
        capabilities: { system: "PICO 4 Pro HMD", codecs: ["h264", "hevc"], features: ["handTracking", "eyeGaze", "edgeWarp", "colorModes", "audioOut", "microphone", "superResolution", "audioSettings", "sharpen", "saturation"], refreshRates: [72, 90] }, pairedSince: "2026-11-29T10:00:00Z" },
      { id: "hs-00000000000000b2", modelId: "pico4pro", reportedName: "PICO 4 Pro", customName: null, via: ["pico"], capabilities: null },
      { id: "hs-00000000000000c3", modelId: "pico4", reportedName: "PICO 4", customName: "Casque de Lou", via: ["app"],
        capabilities: { system: "PICO 4", codecs: ["h264", "hevc"], features: ["handTracking", "edgeWarp"], refreshRates: [72, 90] } },
    ],
  };
  const reply = () => ({ profiles: JSON.parse(JSON.stringify(profiles)), settings: JSON.parse(JSON.stringify(settings)) });
  let pairing = null;
  const vrcft = { available: true, vrcft: true, installed: false, upToDate: false, others: [] };

  let startWithWindows = false;   // Windows' startup apps entry (the real app: app.setLoginItemSettings)
  window.newlink = {
    demo: true,
    async getState() {
      return { app: { version: "0.1.0-dev", startWithWindows }, settings: JSON.parse(JSON.stringify(settings)), headset: Object.assign({}, headset), stats: Object.assign({}, stats),
        profiles: JSON.parse(JSON.stringify(profiles)), logger: { running: true, sessions: 3, lastSession: { start: Date.now() - 3 * 3600e3, durationMin: 366, freezes: 4, crashes: 0 } },
        vrcft: Object.assign({}, vrcft), audio: { cable: null, outputs: ["CABLE Input (VB-Audio Virtual Cable)", "Headphones (USB Audio)", "Speakers (Realtek(R) Audio)"], capturing: ["Headphones (USB Audio)"] } };
    },
    async installVrcft() { await delay(300); Object.assign(vrcft, { installed: true, upToDate: true }); return { ok: true, vrcft: Object.assign({}, vrcft) }; },
    /** changes: {"game.bitrate.hd": 200, ...}. The real app writes the driver's settings and saves settings.json. */
    async setSettings(changes) {
      await delay(120);
      // Like the app while SteamVR runs: a new render resolution or codec waits for SteamVR to restart.
      const restartFor = [];
      if ("game.resolution" in changes && changes["game.resolution"] !== (settings.game || {}).resolution) restartFor.push("eyeSize");
      if (["game.codec", "game.tenBit"].some((k) => k in changes)) restartFor.push("codec");
      for (const [k, v] of Object.entries(changes)) setPath(settings, k, v);
      save();
      if (profiles.viewed !== profiles.active) return { applied: false, saved: true, reason: "other-profile" };
      if (restartFor.length) return { applied: false, saved: true, savedRestartSteamVR: true, restartFor };
      const restart = Object.keys(changes).some((k) => k.startsWith("bodyPoints.") && changes[k] === false);
      return { applied: true, restartSteamVR: restart };
    },
    async viewProfile(id) { if (profiles.headsets.some((h) => h.id === id)) profiles.viewed = id; return reply(); },
    async renameHeadset(a) { const h = profiles.headsets.find((x) => x.id === a.id); h.customName = String(a.name || "").trim().slice(0, 40) || null; return reply(); },
    async mergeHeadsets(a) {
      const from = profiles.headsets.find((x) => x.id === a.from), into = profiles.headsets.find((x) => x.id === a.into);
      into.via = [...new Set(into.via.concat(from.via))].sort();
      if (!into.capabilities) into.capabilities = from.capabilities;
      profiles.headsets = profiles.headsets.filter((x) => x !== from);
      if (profiles.viewed === a.from) profiles.viewed = a.into;
      if (profiles.active === a.from) profiles.active = profiles.connected = a.into;
      return reply();
    },
    async unpairHeadset(id) { const h = profiles.headsets.find((x) => x.id === id); if (h) h.pairedSince = null; return Object.assign(reply(), { ok: !!h }); },
    // Demo only: a headset that is not paired asks to pair; its code is 123456.
    demoPairRequest() { pairing = { name: "PICO 4", headsetId: "00", state: "code", tries: 3 }; emit("pairing", { request: pairing, state: "code", name: "PICO 4" }); },
    async pairCode(code) {
      await delay(300);
      if (!pairing) return { ok: false };
      if (code === "123456") { const name = pairing.name; pairing = null; emit("pairing", { request: null, state: "paired", name }); }
      else { pairing.tries--; pairing.state = "wrong"; emit("pairing", { request: Object.assign({}, pairing), state: "wrong", name: pairing.name }); }
      return { ok: true };
    },
    async forgetHeadset(id) { profiles.headsets = profiles.headsets.filter((x) => x.id !== id); if (profiles.viewed === id) profiles.viewed = profiles.active; return reply(); },
    async launchSteamVR() { await delay(600); headset.steamvr = "running"; headset.streaming = true; emit("headset", Object.assign({}, headset)); },
    // Demo: the real checker (src/update/update.js) run on sample GitHub releases, so no network call is made.
    async checkUpdate(opts) {
      await delay(500);
      const sample = [
        { tag_name: "v0.2.1-beta.1", name: "0.2.1 beta 1", prerelease: true, draft: false, html_url: "https://github.com/", published_at: "2026-12-05T10:00:00Z", assets: [] },
        { tag_name: "v0.2.0", name: "0.2.0", prerelease: false, draft: false, html_url: "https://github.com/", published_at: "2026-12-01T10:00:00Z", assets: [] },
      ];
      const fakeFetch = async () => ({ status: 200, ok: true, json: async () => sample });
      return window.NewLinkUpdate.checkForUpdate({ current: "0.1.0-dev", repository: "demo/demo", includePrereleases: !!(opts && opts.includePrereleases), fetch: fakeFetch });
    },
    async openExternal() { await delay(50); },
    async openViewer() { await delay(200); return { opened: false, reason: "demo" }; },
    async openSessionsFolder() { await delay(200); return { opened: false, reason: "demo" }; },
    async diagnostics() {
      await delay(300);
      return { facts: {}, findings: [
        { id: "hybridGpu", level: "warn", key: "app.diag.gpu.hybrid", vars: { integrated: "AMD Radeon(TM) 610M", discrete: "NVIDIA GeForce RTX 4070 Laptop GPU" } },
        { id: "sw:sonar", level: "warn", key: "app.diag.sw.sonar" },
        { id: "publicNetwork", level: "info", key: "app.diag.net.public", vars: { name: "Home" } },
        { id: "steamvr", level: "ok", key: "app.diag.steamvr.ready" },
        { id: "encoder", level: "ok", key: "app.diag.encoder.ok", vars: { encoder: "NVIDIA HEVC Encoder MFT", gpu: "NVIDIA GeForce RTX 4070", codec: "HEVC" } },
      ] };
    },
    async diagnosticsReport() { await delay(300); return { ok: true, file: "demo" }; },
    // Performance tab: a real analysis (RTX 4070 laptop GPU, 2026-12-02), and a quick pretend run.
    async performance() { await delay(200); return { analysis: demoAnalysis, available: true, running: false }; },
    async performanceRun() {
      for (let i = 0; i <= 10; i++) { await delay(250); emit("performance-progress", { done: i, total: 10, step: i < 7 ? "encode 1792 px 90 Hz" : "quality 1792 px" }); }
      return { ok: true, analysis: Object.assign({}, demoAnalysis, { date: new Date().toISOString() }) };
    },
    // Demo only: what closing the window sends while SteamVR runs.
    demoCloseRequest() { emit("close-request", {}); },
    async setStartWithWindows(on) { await delay(150); startWithWindows = !!on; return { ok: true, enabled: startWithWindows }; },
    async closeApp() { await delay(200); return { ok: true, demo: true }; },
    on(ev, cb) { (listeners[ev] = listeners[ev] || []).push(cb); },
  };
})();
