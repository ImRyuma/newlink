"use strict";
// Reading and writing NewLink's JSON files (settings.json) without ever losing them silently:
//  - a byte order mark (left by some Windows editors and PowerShell) is ignored instead of making the file unreadable;
//  - a file that exists but cannot be read is kept aside (settings.json.unreadable-<time>) before defaults replace it;
//  - writes go through a temporary file; Windows can refuse the rename for a moment (antivirus, indexer, a viewer
//    holding the file), so it is retried, then the file is written in place.
const fs = require("fs");

/** {value, status}: status "ok", "missing" or "unreadable" (then keptAs names the copy put aside). */
function readJsonFile(file) {
  let text;
  try { text = fs.readFileSync(file, "utf8"); } catch (e) { return { value: null, status: e.code === "ENOENT" ? "missing" : "unreadable", error: e.code || String(e) }; }
  try {
    return { value: JSON.parse(text.replace(/^﻿/, "")), status: "ok" };
  } catch (e) {
    const keptAs = file + ".unreadable-" + new Date().toISOString().replace(/[:.]/g, "-");
    try { fs.copyFileSync(file, keptAs); } catch (_) { /* reported without a copy */ }
    return { value: null, status: "unreadable", error: String(e.message || e), keptAs };
  }
}

const sleep = (ms) => Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, ms);

/** Writes value as JSON; returns {ok, attempts, fallback}. Throws only if even the in-place write fails. */
function writeJsonFile(file, value, o = {}) {
  const fsx = o.fs || fs;
  const data = JSON.stringify(value, null, 2);
  const tmp = file + ".tmp";
  fsx.writeFileSync(tmp, data);
  for (let attempt = 1; attempt <= 5; attempt++) {
    try { fsx.renameSync(tmp, file); return { ok: true, attempts: attempt, fallback: false }; }
    catch (e) {
      if (!["EPERM", "EBUSY", "EACCES"].includes(e.code)) throw e;
      sleep(o.retryMs !== undefined ? o.retryMs : 50 * attempt);
    }
  }
  fsx.writeFileSync(file, data);
  try { fsx.unlinkSync(tmp); } catch (_) { /* left behind, harmless */ }
  return { ok: true, attempts: 5, fallback: true };
}

module.exports = { readJsonFile, writeJsonFile };
