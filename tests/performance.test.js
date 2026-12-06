"use strict";
const assert = require("assert");
const fs = require("fs");
const os = require("os");
const path = require("path");
const { EventEmitter } = require("events");
const perf = require("../src/service/performance");

// Slowest 1 % of frames (busyP99Ms) measured on an RTX 4070 laptop GPU, 2026-12-02 (90 Hz: 11.1 ms a frame).
const ANALYSIS = {
  runs: [
    { size: 1408, fps: 90, ok: true, busyP99Ms: 7.9 },
    { size: 1792, fps: 90, ok: true, busyP99Ms: 8.45 },
    { size: 2096, fps: 90, ok: true, busyP99Ms: 9.36 },
    { size: 2208, fps: 90, ok: true, busyP99Ms: 10.09 },
    { size: 1792, fps: 120, ok: true, busyP99Ms: 6.91 },
    { size: 2096, fps: 120, ok: false, busyP99Ms: 8.84 },
    { size: 2208, fps: 120, ok: false, error: "skipped (a smaller size already failed)" },
  ],
  system: { gpus: [{ name: "NVIDIA GeForce RTX 4070 Laptop GPU", tested: true }, { name: "AMD Radeon 610M", tested: false }] },
};
const PRESETS = { smooth: { width: 1728 }, sd: { width: 1920 }, hd: { width: 2208 }, ultra: { width: 2592 } };
// Foveated, balanced (engine.js warpEncodeSize): 1728 -> 1280, 1920 -> 1424, 2208 -> 1632, 2592 -> 1920.
const foveated = (w) => require("../src/service/engine").warpEncodeSize(w, { foveaPreset: "balanced" });

module.exports = [
  ["verdict: room to spare, tight, too heavy, not measured", () => {
    assert.strictEqual(perf.verdict(ANALYSIS, 1792, 90).level, "ok");       // 8.45 of 11.1 ms: 76 %
    assert.strictEqual(perf.verdict(ANALYSIS, 2096, 90).level, "tight");    // 9.36: 84 %, stuttered in game
    assert.strictEqual(perf.verdict(ANALYSIS, 2096, 120).level, "over");
    assert.strictEqual(perf.verdict(ANALYSIS, 2208, 120).level, "over");    // skipped after a smaller size failed
    assert.strictEqual(perf.verdict(ANALYSIS, 1792, 72).level, "unknown");  // rate not measured
    assert.strictEqual(perf.verdict(null, 1792, 90).level, "unknown");
  }],
  ["verdict: a size between two tested ones takes the larger one's result", () => {
    const v = perf.verdict(ANALYSIS, 1900, 90);
    assert.strictEqual(v.size, 2096);
    assert.strictEqual(v.level, "tight");
    assert.strictEqual(perf.verdict(ANALYSIS, 2400, 90).level, "unknown");   // beyond the largest, which passed
    assert.strictEqual(perf.verdict(ANALYSIS, 2400, 120).level, "over");     // beyond the largest, which failed
  }],
  ["recommend: the best preset with room to spare, keeping foveated encoding", () => {
    const plain = perf.recommend(ANALYSIS, { fps: 90, presets: PRESETS, encodeSize: (w) => w });
    assert.strictEqual(plain.resolution, "smooth");   // 1728 plain sends 1792: ok; 1920 takes 2096's tight result
    const fov = perf.recommend(ANALYSIS, { fps: 90, presets: PRESETS, encodeSize: foveated });
    assert.strictEqual(fov.resolution, "hd");         // 1632 px sent: within 1792's result; ultra's 1920 is tight
    assert.strictEqual(fov.encodeSize, 1632);
    assert.strictEqual(perf.recommend(null, { presets: PRESETS, encodeSize: foveated }), null);
  }],
  ["outdated when the tested GPU is gone", () => {
    assert.strictEqual(perf.outdated(ANALYSIS, ["NVIDIA GeForce RTX 4070 Laptop GPU"]), false);
    assert.strictEqual(perf.outdated(ANALYSIS, ["NVIDIA GeForce RTX 5080"]), true);
    assert.strictEqual(perf.outdated(ANALYSIS, []), false);   // nothing known about the GPUs now
  }],
  ["run: follows the progress lines and keeps the result with its date", async () => {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), "nl-perf-"));
    const exe = path.join(dir, "newlink_analyzer.exe");
    fs.writeFileSync(exe, "");
    const file = path.join(dir, "NewLink", "performance.json");
    let args = null;
    const spawnFn = (_exe, a) => {
      args = a;
      const p = new EventEmitter();
      p.stdout = new EventEmitter();
      p.stderr = new EventEmitter();
      setImmediate(() => {
        p.stdout.emit("data", Buffer.from("progress 0 3 encoders\nprogress 1 3 enc"));
        p.stdout.emit("data", Buffer.from("ode 1792 px 90 Hz\nprogress 3 3 done\n"));
        fs.writeFileSync(a[a.indexOf("--out") + 1], JSON.stringify({ version: 1, runs: ANALYSIS.runs, seconds: 81 }));
        p.emit("close", 0);
      });
      return p;
    };
    const steps = [];
    const a = await perf.run({ exe, file, spawnFn, onProgress: (s) => steps.push(s) });
    assert.deepStrictEqual(steps.map((s) => s.step), ["encoders", "encode 1792 px 90 Hz", "done"]);
    assert.strictEqual(steps[1].done, 1);
    assert.ok(args.includes("--sizes") && args.includes("--fps"));
    assert.ok(a.date && perf.load(file).date === a.date);
    assert.ok(!fs.existsSync(file + ".new"));
    fs.rmSync(dir, { recursive: true, force: true });
  }],
  ["run: fails without the analyzer or when it fails", async () => {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), "nl-perf-"));
    await assert.rejects(perf.run({ exe: path.join(dir, "none.exe"), file: path.join(dir, "p.json") }), /missing/);
    const exe = path.join(dir, "a.exe");
    fs.writeFileSync(exe, "");
    const spawnFn = () => {
      const p = new EventEmitter();
      p.stdout = new EventEmitter();
      p.stderr = new EventEmitter();
      setImmediate(() => { p.stderr.emit("data", Buffer.from("cannot write x")); p.emit("close", 1); });
      return p;
    };
    await assert.rejects(perf.run({ exe, file: path.join(dir, "p.json"), spawnFn }), /cannot write/);
    assert.strictEqual(perf.load(path.join(dir, "p.json")), null);
    fs.rmSync(dir, { recursive: true, force: true });
  }],
];
