"use strict";
const assert = require("assert");
const fs = require("fs");
const os = require("os");
const path = require("path");
const { applyEngine, driverState, readDriverState, newlinkStreamSettings, removeOldFingersDriver, writeDriverSettings, writeSession,
  readDriverActive, parseKeyValues, requestSteamVRQuit } = require("../src/service/engine");
const { RESOLUTIONS } = require("../src/config/resolutions");

function sandbox(settings) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "newlink-engine-"));
  const source = path.join(dir, "built");
  fs.mkdirSync(path.join(source, "bin", "win64"), { recursive: true });
  fs.writeFileSync(path.join(source, "driver.vrdrivermanifest"), "{}");
  fs.writeFileSync(path.join(source, "bin", "win64", "driver_newlink.dll"), "dll");
  const config = path.join(dir, "config");
  fs.mkdirSync(config);
  const pico = "C:/Program Files/Other/openvr_driver/";   // another HMD driver already registered
  const vrpaths = path.join(dir, "openvrpaths.vrpath");
  fs.writeFileSync(vrpaths, JSON.stringify({ config: [config], runtime: ["x"], external_drivers: [pico] }));
  const file = path.join(config, "steamvr.vrsettings");
  fs.writeFileSync(file, JSON.stringify(settings));
  return { source, vrpaths, pico, file, target: path.join(dir, "NewLink", "steamvr", "newlink"), backup: path.join(dir, "bk", "engine-backup.json") };
}
const read = (f) => JSON.parse(fs.readFileSync(f, "utf8"));

module.exports = [
  ["reinstalling drops SteamVR's tinted copies of the icons that changed", () => {
    const s = sandbox({});
    const src = path.join(s.source, "resources", "icons"), dst = path.join(s.target, "resources", "icons");
    fs.mkdirSync(src, { recursive: true });
    fs.writeFileSync(path.join(src, "a_ready.png"), "old");
    fs.writeFileSync(path.join(src, "b_ready.png"), "same");
    applyEngine(true, s);
    // SteamVR's tints, made after the install
    const later = new Date(Date.now() + 60000);
    for (const n of ["a_ready.b4bfb144.png", "b_ready.b4bfb144.png"]) {
      fs.writeFileSync(path.join(dst, n), "tint");
      fs.utimesSync(path.join(dst, n), later, later);
    }
    fs.writeFileSync(path.join(src, "a_ready.png"), "new drawing");
    applyEngine(true, s);
    assert.strictEqual(fs.readFileSync(path.join(dst, "a_ready.png"), "utf8"), "new drawing");
    assert.ok(!fs.existsSync(path.join(dst, "a_ready.b4bfb144.png")), "tint of the redrawn icon removed");
    assert.ok(fs.existsSync(path.join(dst, "b_ready.b4bfb144.png")), "tint of an unchanged icon kept");
    // a tint older than its icon (left by an earlier version) goes too
    const before = new Date(Date.now() - 3600000);
    fs.utimesSync(path.join(dst, "b_ready.b4bfb144.png"), before, before);
    applyEngine(true, s);
    assert.ok(!fs.existsSync(path.join(dst, "b_ready.b4bfb144.png")));
  }],
  ["installing registers the driver and leaves the other HMD drivers alone", () => {
    const s = sandbox({ steamvr: { ipd: 0.063 }, driver_pico: { enable: true } });
    const r = applyEngine(true, s);
    assert.deepStrictEqual([r.ok, r.active, r.changed], [true, true, true]);
    assert.deepStrictEqual(read(s.vrpaths).external_drivers.length, 2);
    const st = read(s.file);
    assert.strictEqual(st.driver_pico.enable, true, "another streaming app's driver stays on");
    assert.strictEqual(st.steamvr.forcedDriver, undefined, "SteamVR started by another app stays theirs");
    assert.strictEqual(st.steamvr.ipd, 0.063, "other settings kept");
    assert.deepStrictEqual(Object.keys(st.driver_newlink), ["enable"], "no stream settings in SteamVR's file");
    assert.ok(fs.existsSync(path.join(s.target, "bin", "win64", "driver_newlink.dll")));
  }],
  ["puts back the PICO driver an older version turned off for good", () => {
    // Installed by an older version: driver_pico/enable turned off and its previous value (absent) kept in the backup.
    const s = sandbox({ driver_pico: { enable: false }, driver_newlink: { enable: true } });
    fs.mkdirSync(path.dirname(s.backup), { recursive: true });
    fs.writeFileSync(s.backup, JSON.stringify({ driver_pico: { enable: null }, driver_newlink: { enable: null } }));
    applyEngine(true, s);
    assert.strictEqual((read(s.file).driver_pico || {}).enable, undefined, "back to SteamVR's default");
    assert.deepStrictEqual(read(s.backup), { driver_newlink: { enable: null } }, "done once");
    // A value the user changed since is theirs.
    const u = sandbox({ driver_pico: { enable: true } });
    fs.mkdirSync(path.dirname(u.backup), { recursive: true });
    fs.writeFileSync(u.backup, JSON.stringify({ driver_pico: { enable: false }, driver_newlink: { enable: null } }));
    applyEngine(true, u);
    assert.strictEqual(read(u.file).driver_pico.enable, true);
  }],
  ["moves the stream settings out of SteamVR's file once NewLink's own file has them", () => {
    const old = { eyeSize: 1832, bitrateKbps: 60000, codec: "hevc", micDevice: "", enable: true, headsetFov: "1 2 3 4 5 6 7 8",
      forcedDriverBefore: "", headsetHost: "192.168.1.9" };
    const s = sandbox({ driver_newlink: old });
    applyEngine(true, s);
    assert.strictEqual(read(s.file).driver_newlink.eyeSize, 1832, "kept until the settings file is written");
    applyEngine(true, Object.assign({ settingsMoved: true }, s));
    assert.deepStrictEqual(read(s.file).driver_newlink,
      { enable: true, headsetFov: "1 2 3 4 5 6 7 8", forcedDriverBefore: "", headsetHost: "192.168.1.9" },
      "SteamVR's switch, the driver's memory and hand-set development values stay");
  }],
  ["writes the driver's settings and the session to NewLink's own files", () => {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), "newlink-files-"));
    const file = path.join(dir, "driver-settings.txt");
    assert.ok(writeDriverSettings({ eyeSize: 2208, codec: "hevc", micDevice: "", audioDevice: "A|B", skip: undefined }, file));
    assert.strictEqual(fs.readFileSync(file, "utf8"), "eyeSize=2208\ncodec=hevc\nmicDevice=\naudioDevice=A|B\n");
    assert.deepStrictEqual(parseKeyValues("a=1\r\nb=x=y\n=bad\nnoequals\n"), { a: "1", b: "x=y" });
    const session = path.join(dir, "session.txt");
    assert.ok(writeSession({ name: "PICO 4 Pro" }, session, () => 1700000000000));
    assert.deepStrictEqual(parseKeyValues(fs.readFileSync(session, "utf8")), { at: "1700000000", pid: String(process.pid), headset: "PICO 4 Pro" });
    writeSession({ name: "PICO 4 Pro", address: "192.168.1.64" }, session, () => 1700000000000);
    assert.strictEqual(parseKeyValues(fs.readFileSync(session, "utf8")).address, "192.168.1.64", "where the driver connects");
    writeSession(null, session);
    assert.ok(!fs.existsSync(session), "cleared when the headset leaves");
  }],
  ["asks the driver to close SteamVR with a dated request", () => {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), "newlink-quit-"));
    const file = path.join(dir, "steamvr-quit.request");
    assert.ok(requestSteamVRQuit(file, () => 1700000000000));
    assert.deepStrictEqual(parseKeyValues(fs.readFileSync(file, "utf8")), { at: "1700000000" });
  }],
  ["tells whether the driver took the headset in the running SteamVR", () => {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), "newlink-status-"));
    const file = path.join(dir, "driver-status.txt");
    assert.strictEqual(readDriverActive({ file }), null, "no file");
    fs.writeFileSync(file, "active=0\npid=4242\nat=1\n");
    assert.strictEqual(readDriverActive({ file, alive: (p) => p === 4242 }), false);
    fs.writeFileSync(file, "active=1\npid=4242\nat=1\n");
    assert.strictEqual(readDriverActive({ file, alive: (p) => p === 4242 }), true);
    assert.strictEqual(readDriverActive({ file, alive: () => false }), null, "written by a SteamVR that has exited");
  }],
  ["removing it puts every replaced value back exactly", () => {
    const original = { steamvr: { ipd: 0.063, forcedDriver: "lighthouse" }, driver_pico: { enable: true } };
    const s = sandbox(original);
    applyEngine(true, Object.assign({ forceNext: true }, s));
    assert.strictEqual(read(s.file).steamvr.forcedDriver, "newlink", "NewLink's own start");
    assert.strictEqual(read(s.file).driver_newlink.forcedDriverBefore, "lighthouse", "for the driver to put back");
    applyEngine(true, Object.assign({ forceNext: true }, s));  // a second call must not overwrite the saved values
    const r = applyEngine(false, s);
    assert.deepStrictEqual([r.ok, r.active], [true, false]);
    const st = read(s.file);
    assert.deepStrictEqual(st.steamvr, original.steamvr);
    assert.deepStrictEqual(st.driver_pico, original.driver_pico);
    assert.strictEqual(st.driver_newlink, undefined, "NewLink's section goes entirely");
    assert.deepStrictEqual(read(s.vrpaths).external_drivers, [s.pico]);
    assert.ok(!fs.existsSync(s.backup));
  }],
  ["SteamVR is NewLink's only for the start NewLink makes", () => {
    // An older version left steamvr/forcedDriver set: the next sync without a start takes it back.
    const s = sandbox({ steamvr: { forcedDriver: "newlink" }, driver_newlink: { forcedDriverBefore: "" } });
    applyEngine(true, s);
    assert.strictEqual((read(s.file).steamvr || {}).forcedDriver, undefined);
    applyEngine(true, Object.assign({ forceNext: true }, s));
    assert.strictEqual(read(s.file).steamvr.forcedDriver, "newlink");
    assert.strictEqual(read(s.file).driver_newlink.forcedDriverBefore, "");
    const at = read(s.file).driver_newlink.forcedAt;
    assert.ok(Math.abs(at - Date.now() / 1000) < 60, "dated, so the driver ignores a leftover request");
    applyEngine(true, s);
    assert.strictEqual(read(s.file).driver_newlink.forcedAt, undefined, "taken back with the flag");
    // Another app's forced driver is left alone when NewLink does not start SteamVR.
    const v = sandbox({ steamvr: { forcedDriver: "vd" } });
    applyEngine(true, v);
    assert.strictEqual(read(v.file).steamvr.forcedDriver, "vd");
  }],
  ["the driver's enable switch is the user's after the first install", () => {
    const s = sandbox({});
    assert.strictEqual(applyEngine(true, s).driver, "on");
    assert.strictEqual(read(s.file).driver_newlink.enable, true, "enabled the first time");
    // Turned off in SteamVR's add-ons to use another streaming app: kept off, reported, and never forced.
    const st = read(s.file); st.driver_newlink.enable = false; fs.writeFileSync(s.file, JSON.stringify(st));
    const r = applyEngine(true, Object.assign({ forceNext: true }, s));
    assert.strictEqual(r.driver, "off");
    assert.strictEqual(read(s.file).driver_newlink.enable, false);
    assert.strictEqual((read(s.file).steamvr || {}).forcedDriver, undefined);
    assert.strictEqual(readDriverState(s), "off");
    assert.strictEqual(driverState({ driver_newlink: { blocked_by_safe_mode: true } }), "safe-mode");
    assert.strictEqual(driverState({}), "on");
  }],
  ["reports a missing build or SteamVR", () => {
    const s = sandbox({});
    assert.strictEqual(applyEngine(true, Object.assign({}, s, { source: path.join(s.source, "nope") })).reason, "driver-missing");
    assert.strictEqual(applyEngine(true, Object.assign({}, s, { vrpaths: s.vrpaths + ".none" })).reason, "steamvr-not-installed");
  }],
  ["turns the streaming tab into the NewLink driver's settings", () => {
    const game = { resolution: "hd", bitrate: { hd: 150 }, codec: "hevc", sharpenRate: 65, colorMode: "hsv1_4" };
    assert.deepStrictEqual(newlinkStreamSettings(game, RESOLUTIONS),
      { eyeSize: 2208, encodeSize: 0, bitrateKbps: 75000, adaptiveBitrate: 1, foveaGaze: 0, codec: "hevc", tenBit: 1, colorMode: "hsv1_4", sharpenPercent: 65, saturationPercent: 140, superResolution: "ngsr" },
      "super resolution keeps the full picture and sharpens it in the headset");
    assert.strictEqual(newlinkStreamSettings(Object.assign({}, game, { edgeCompression: true }), RESOLUTIONS).encodeSize, 1632);
    assert.strictEqual(newlinkStreamSettings(Object.assign({}, game, { edgeCompression: true, resolution: "ultra" }), RESOLUTIONS).encodeSize, 1920,
      "larger renders encode the same share");
    assert.strictEqual(newlinkStreamSettings(Object.assign({}, game, { edgeCompression: true, resolution: "uhd" }), RESOLUTIONS).encodeSize, 2208,
      "at most what the headset decodes");
    const plain = newlinkStreamSettings({ resolution: "sd", bitrate: {}, codec: "avc", colorMode: "weird" }, RESOLUTIONS);
    assert.deepStrictEqual(plain, { eyeSize: 1920, encodeSize: 0, bitrateKbps: 30000, adaptiveBitrate: 1, foveaGaze: 0, codec: "h264", tenBit: 0, colorMode: "default", sharpenPercent: 0, saturationPercent: 140, superResolution: "ngsr" });
    assert.strictEqual(newlinkStreamSettings({}, RESOLUTIONS).sharpenPercent, 0, "off unless set");
    assert.strictEqual(newlinkStreamSettings({ sharpenRate: 140 }, RESOLUTIONS).sharpenPercent, 100);
    assert.strictEqual(newlinkStreamSettings({ adaptiveBitrate: false }, RESOLUTIONS).adaptiveBitrate, 0, "adaptive bitrate turned off");
    assert.strictEqual(newlinkStreamSettings({ superResolutionMode: "gsr" }, RESOLUTIONS).superResolution, "gsr");
    assert.strictEqual(newlinkStreamSettings({ superResolutionMode: "off" }, RESOLUTIONS).superResolution, "off");
    assert.strictEqual(newlinkStreamSettings({ superResolutionMode: "weird" }, RESOLUTIONS).superResolution, "ngsr", "NGSR unless GSR or off");
    const fov = newlinkStreamSettings(Object.assign({}, game, { foveated: true }), RESOLUTIONS);
    assert.deepStrictEqual([fov.encodeSize, fov.foveaGaze], [1632, 1], "the foveated encoder compresses like the edges, and follows the eyes");
    assert.strictEqual(fov.warpEdgePercent, 25, "the border quality goes to the driver, which sizes the zone 1:1");
    const light = newlinkStreamSettings(Object.assign({}, game, { foveated: true, foveaPreset: "light", foveaSize: 60 }), RESOLUTIONS);
    assert.deepStrictEqual([light.encodeSize, light.warpEdgePercent], [1472, 15], "a preset ignores the sliders");
    const sharp = newlinkStreamSettings(Object.assign({}, game, { foveated: true, foveaPreset: "sharp" }), RESOLUTIONS);
    assert.deepStrictEqual([sharp.encodeSize, sharp.warpEdgePercent], [1888, 45], "the sharpest preset encodes more");
    assert.strictEqual(newlinkStreamSettings(Object.assign({}, game, { foveated: true, foveaPreset: "nope" }), RESOLUTIONS).encodeSize, 1632,
      "an unknown preset is the balanced one");
    assert.strictEqual(fov.warpCurve, undefined, "only the linear fall: no curve setting");
    const big = newlinkStreamSettings(Object.assign({}, game, { foveated: true, foveaPreset: "custom", foveaSize: 50, foveaQuality: 50 }), RESOLUTIONS);
    assert.deepStrictEqual([big.encodeSize, big.warpEdgePercent], [1936, 50], "a larger zone and more quality outside encode more pixels");
    const small = newlinkStreamSettings(Object.assign({}, game, { edgeCompression: true, foveaPreset: "custom", foveaSize: 15, foveaQuality: 10 }), RESOLUTIONS);
    assert.deepStrictEqual([small.encodeSize, small.warpEdgePercent], [1376, 10], "a small zone and little quality outside encode fewer");
    const odd = newlinkStreamSettings(Object.assign({}, game, { foveated: true, resolution: "ultra", foveaPreset: "custom", foveaSize: 500, foveaQuality: "x" }), RESOLUTIONS);
    assert.deepStrictEqual([odd.encodeSize, odd.warpEdgePercent], [2112, 25], "out-of-range sliders are clamped (a 50 % zone)");
    const half = newlinkStreamSettings(Object.assign({}, game, { foveated: true, foveaPreset: "custom", foveaSize: 17.5, foveaQuality: 25 }), RESOLUTIONS);
    assert.strictEqual(half.encodeSize, 1536, "the zone keeps its half percent (35 % shown)");
    assert.strictEqual(plain.warpEdgePercent, undefined, "no border quality without compression");
    assert.strictEqual(newlinkStreamSettings({ codec: "av1" }, RESOLUTIONS).codec, "hevc", "an older AV1 choice falls back to HEVC");
    assert.strictEqual(newlinkStreamSettings({ codec: "hevc", tenBit: false }, RESOLUTIONS).tenBit, 0, "10-bit can be turned off");
    assert.strictEqual(newlinkStreamSettings({}, RESOLUTIONS).tenBit, 1, "10-bit is on by default");
    assert.strictEqual(newlinkStreamSettings({ saturation: 165 }, RESOLUTIONS).saturationPercent, 165);
    assert.strictEqual(newlinkStreamSettings({ saturation: 500 }, RESOLUTIONS).saturationPercent, 200, "kept within 100-200 %");
  }],
  ["removes the progressive trigger driver of older versions", () => {
    const s = sandbox({});
    const old = path.join(path.dirname(s.target), "newlink_fingers");
    fs.mkdirSync(old, { recursive: true });
    const vp = read(s.vrpaths);
    vp.external_drivers.unshift(old.split(path.sep).join("/"));
    fs.writeFileSync(s.vrpaths, JSON.stringify(vp));
    assert.strictEqual(removeOldFingersDriver({ vrpaths: s.vrpaths, target: old }), true);
    assert.deepStrictEqual(read(s.vrpaths).external_drivers, [s.pico]);
    assert.ok(!fs.existsSync(old));
    assert.strictEqual(removeOldFingersDriver({ vrpaths: s.vrpaths, target: old }), false, "nothing left to remove");
  }],
  ["stops and resumes the driver's stream through its flag file", () => {
    const { setStreamStopped } = require("../src/service/engine.js");
    const file = path.join(fs.mkdtempSync(path.join(os.tmpdir(), "nl-stop-")), "NewLink", "stream-stopped");
    assert.ok(setStreamStopped(true, file) && fs.existsSync(file));
    assert.ok(setStreamStopped(false, file) && !fs.existsSync(file));
    assert.ok(setStreamStopped(false, file), "nothing to remove is fine");
  }],
  ["hands the live stream settings to the running driver as key=value lines", () => {
    const { writeStreamLive, LIVE_KEYS } = require("../src/service/engine.js");
    const file = path.join(fs.mkdtempSync(path.join(os.tmpdir(), "nl-live-")), "NewLink", "stream-live.txt");
    const v = newlinkStreamSettings({ colorMode: "hsv1_4", saturation: 165, sharpenRate: 70 }, RESOLUTIONS);
    assert.ok(writeStreamLive(v, file));
    assert.strictEqual(fs.readFileSync(file, "utf8"), "colorMode=hsv1_4\nsaturationPercent=165\nsuperResolution=ngsr\nsharpenPercent=70\nadaptiveBitrate=1\nfoveaGaze=0\nbitrateKbps=50000\nencodeSize=0\n");
    assert.ok(LIVE_KEYS.includes("game.bitrate") && LIVE_KEYS.includes("game.foveated") && !LIVE_KEYS.includes("game.resolution"), "presets apply live, the render resolution does not");
    assert.ok(LIVE_KEYS.includes("game.superResolutionMode") && LIVE_KEYS.includes("game.colorMode") && LIVE_KEYS.includes("audio.micVolume") && LIVE_KEYS.includes("game.adaptiveBitrate"));
  }],
  ["turns the tracking tab into the NewLink driver's face and body settings", () => {
    const { newlinkTrackingSettings } = require("../src/service/engine.js");
    assert.deepStrictEqual(newlinkTrackingSettings({}), { handTracking: 0, handSmoothing: 30, handSeparateRing: 1, faceTracking: 0, faceSend: 1, faceProtocol: 1, bodyTrackers: "" });
    assert.deepStrictEqual(newlinkTrackingSettings({
      lab: { faceTrackingMode: 4, faceTrackingTransferProtocol: 2, bodyTracking: true },
      bodyPoints: { ankles: true, waist: true, knees: false },
    }), { handTracking: 0, handSmoothing: 30, handSeparateRing: 1, faceTracking: 4, faceSend: 1, faceProtocol: 1, bodyTrackers: "waist,ankles" });
    assert.strictEqual(newlinkTrackingSettings({ lab: { faceTrackingSend: false } }).faceSend, 0, "toggle off");
    assert.strictEqual(newlinkTrackingSettings({ game: { handTracking: true } }).handTracking, 1, "hand tracking on");
    assert.strictEqual(newlinkTrackingSettings({ game: { handSmoothing: 140 } }).handSmoothing, 100, "smoothing capped");
    assert.strictEqual(newlinkTrackingSettings({ lab: { faceTrackingTransferProtocol: 0, bodyTracking: false },
      bodyPoints: { waist: true } }).bodyTrackers, "", "body tracking off: no trackers");
  }],
  ["turns the audio tab into the NewLink driver's volumes", () => {
    const { newlinkAudioSettings, writeStreamLive } = require("../src/service/engine.js");
    assert.deepStrictEqual(newlinkAudioSettings({}), { headsetVolume: 100, micVolume: 100, micNoiseSuppression: 1, micEnabled: 1, audioDevice: "" });
    assert.deepStrictEqual(newlinkAudioSettings({ headsetVolume: 140, micVolume: 250, micDenoise: false, source: "off", micEnabled: false }),
      { headsetVolume: 100, micVolume: 200, micNoiseSuppression: 0, micEnabled: 0, audioDevice: "off" });
    assert.strictEqual(newlinkAudioSettings({ source: "auto" }).audioDevice, "");
    assert.strictEqual(newlinkAudioSettings({ source: " Speakers (USB) | Line 1 |" }).audioDevice, "Speakers (USB)|Line 1");
    const file = path.join(fs.mkdtempSync(path.join(os.tmpdir(), "nl-live-")), "NewLink", "stream-live.txt");
    assert.ok(writeStreamLive(newlinkAudioSettings({ headsetVolume: 40, micVolume: 150 }), file));
    assert.strictEqual(fs.readFileSync(file, "utf8"), "headsetVolume=40\nmicVolume=150\nmicNoiseSuppression=1\nmicEnabled=1\naudioSource=auto\n");
    assert.ok(writeStreamLive(newlinkAudioSettings({ source: "Speakers (USB)|Line 1" }), file));
    assert.ok(fs.readFileSync(file, "utf8").includes("audioSource=Speakers (USB)|Line 1\n"));
  }],
];
