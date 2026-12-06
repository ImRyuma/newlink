"use strict";
const assert = require("assert");
const fs = require("fs");
const os = require("os");
const path = require("path");
const { LoggerControl } = require("../src/service/logger");

function sandbox() {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), "newlink-logger-"));
  const appDir = path.join(root, "app"), local = path.join(root, "local");
  fs.mkdirSync(appDir, { recursive: true });
  return { appDir, local };
}

module.exports = [
  ["prefers NewLink's own logger, else a separate install", () => {
    const s = sandbox();
    const l = new LoggerControl({ appDir: s.appDir, localAppData: s.local, isRunning: async () => false });
    assert.strictEqual(l.exe(), null);
    fs.mkdirSync(path.join(s.local, "Programs", "VRPerformanceLogger"), { recursive: true });
    fs.writeFileSync(l.standaloneExe(), "");
    assert.strictEqual(l.exe(), l.standaloneExe());
    fs.mkdirSync(path.join(s.appDir, "logger"), { recursive: true });
    fs.writeFileSync(l.bundledExe(), "");
    assert.strictEqual(l.exe(), l.bundledExe());
  }],
  ["leaves a logger it did not start alone", async () => {
    const s = sandbox();
    fs.mkdirSync(path.join(s.appDir, "logger"), { recursive: true });
    fs.writeFileSync(path.join(s.appDir, "logger", "VRPerformanceLogger.exe"), "");
    const l = new LoggerControl({ appDir: s.appDir, localAppData: s.local, isRunning: async () => true });
    assert.deepStrictEqual(await l.start(), { ok: true, already: true });
    assert.strictEqual(l.started, false);
    assert.deepStrictEqual(await l.stop(), { ok: true, skipped: true });
  }],
  ["writes the sampling interval for the logger, bounded to 1-30 s", () => {
    const s = sandbox();
    const l = new LoggerControl({ appDir: s.appDir, localAppData: s.local, isRunning: async () => false });
    const file = path.join(l.dataDir(), "settings.ini");
    assert.strictEqual(l.writeOptions({ sampleSec: 5 }).sampleSec, 5);
    assert.match(fs.readFileSync(file, "utf8"), /^sample_sec = 5$/m);
    assert.strictEqual(l.writeOptions({ sampleSec: 5 }).unchanged, true);
    assert.strictEqual(l.writeOptions({ sampleSec: 99 }).sampleSec, 30);
    assert.strictEqual(l.writeOptions({ sampleSec: 0 }).sampleSec, 1);
    assert.strictEqual(l.writeOptions({}).sampleSec, 1);
    assert.strictEqual(LoggerControl.sampleSec("12.4"), 12);
    assert.strictEqual(LoggerControl.sampleSec("abc"), 1);
  }],
  ["leaves the headset's live values for the logger", () => {
    const s = sandbox();
    const l = new LoggerControl({ appDir: s.appDir, localAppData: s.local, isRunning: async () => false });
    l.writeHeadsetTelemetry({ battery: { percent: 80 }, thermalStatus: 1 }, "PICO 4 Pro HMD", 1234);
    l.writeHeadsetTelemetry({ battery: { percent: 79 }, thermalStatus: 1 }, "PICO 4 Pro HMD", 2345);
    const j = JSON.parse(fs.readFileSync(l.liveFile(), "utf8"));
    assert.deepStrictEqual(j, { t: 2345, source: "newlink-app", model: "PICO 4 Pro HMD", battery: { percent: 79 }, thermalStatus: 1 });
    assert.ok(l.liveFile().startsWith(l.dataDir()));
    assert.ok(!fs.existsSync(l.liveFile() + ".tmp"));
  }],
  ["lists sessions in day folders and in the older one-folder-per-session layout", () => {
    const s = sandbox();
    const l = new LoggerControl({ appDir: s.appDir, localAppData: s.local, isRunning: async () => false });
    const root = l.sessionsDir();
    assert.strictEqual(root, path.join(l.dataDir(), "sessions"));
    assert.deepStrictEqual(LoggerControl.listSessions(root), []);
    for (const d of ["2026-12-05/14-30-05", "2026-12-05/09-00-00", "2026-12-04/23-59-59", "20261203_100000", "2026-12-05/notes", "other"])
      fs.mkdirSync(path.join(root, d), { recursive: true });
    fs.writeFileSync(path.join(root, "2026-12-06"), "");   // a file, not a day folder
    assert.deepStrictEqual(LoggerControl.listSessions(root), [
      { id: "20261203_100000", dir: path.join(root, "20261203_100000") },
      { id: "20261204_235959", dir: path.join(root, "2026-12-04", "23-59-59") },
      { id: "20261205_090000", dir: path.join(root, "2026-12-05", "09-00-00") },
      { id: "20261205_143005", dir: path.join(root, "2026-12-05", "14-30-05") },
    ]);
  }],
  ["reports a missing logger", async () => {
    const s = sandbox();
    const l = new LoggerControl({ appDir: s.appDir, localAppData: s.local, isRunning: async () => false });
    assert.strictEqual((await l.start()).reason, "not-installed");
    assert.strictEqual((await l.openViewer()).reason, "not-installed");
  }],
];
