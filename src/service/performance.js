"use strict";
// Performance analysis of this PC (newlink_analyzer.exe, stream/analyzer/analyzer.cpp): runs it, keeps its result in
// %APPDATA%\NewLink\performance.json, and turns it into verdicts and recommended settings.
//
// What the results mean for a setting: src/config/performance-verdict.js (shared with the window).
const fs = require("fs");
const path = require("path");
const { spawn } = require("child_process");

const { COMFORT, verdict, recommend, outdated } = require(path.join(__dirname, "..", "config", "performance-verdict.js"));
// Encoded sizes per eye tested: the foveated presets' (1408 to 2208) and the plain renders' (1728 to 2592).
const SIZES = [1408, 1632, 1792, 1920, 2208, 2592];
const RATES = [72, 90, 120];
const BITRATE_MBPS = 150;

const analysisFile = (appData) => path.join(appData, "NewLink", "performance.json");

/** The stored analysis, or null. */
function load(file) {
  try {
    const a = JSON.parse(fs.readFileSync(file, "utf8"));
    return a && Array.isArray(a.runs) ? a : null;
  } catch (_) { return null; }
}

/**
 * Runs the analyzer. onProgress({ done, total, step }) follows its progress lines. Resolves to the analysis (also saved
 * to file, with its date), or rejects with the analyzer's error.
 */
function run({ exe, file, onProgress = () => {}, sizes = SIZES, rates = RATES, bitrate = BITRATE_MBPS, spawnFn = spawn }) {
  return new Promise((resolve, reject) => {
    if (!fs.existsSync(exe)) { reject(new Error("analyzer missing")); return; }
    fs.mkdirSync(path.dirname(file), { recursive: true });
    const tmp = file + ".new";
    try { fs.unlinkSync(tmp); } catch (_) { /* none */ }
    const p = spawnFn(exe, ["--out", tmp, "--sizes", sizes.join(","), "--fps", rates.join(","), "--bitrate", String(bitrate)],
      { windowsHide: true, stdio: ["ignore", "pipe", "pipe"] });
    let buf = "", err = "";
    p.stdout.on("data", (d) => {
      buf += d.toString();
      let i;
      while ((i = buf.indexOf("\n")) >= 0) {
        const m = /^progress (\d+) (\d+) (.*)$/.exec(buf.slice(0, i).trim());
        buf = buf.slice(i + 1);
        if (m) onProgress({ done: Number(m[1]), total: Number(m[2]), step: m[3] });
      }
    });
    p.stderr.on("data", (d) => { err += d.toString(); });
    p.on("error", reject);
    p.on("close", (code) => {
      const a = load(tmp);
      if (code !== 0 || !a) { reject(new Error(err.trim() || "analyzer exit " + code)); return; }
      a.date = new Date().toISOString();
      fs.writeFileSync(file, JSON.stringify(a, null, 1));
      try { fs.unlinkSync(tmp); } catch (_) { /* gone */ }
      resolve(a);
    });
  });
}

module.exports = { COMFORT, SIZES, RATES, BITRATE_MBPS, analysisFile, load, run, verdict, recommend, outdated };
