"use strict";
// Run by the uninstaller (package/NewLink.iss) with NewLink's runtime as plain Node.js: unregisters NewLink's
// SteamVR driver and puts back the SteamVR settings it replaced (engine.js applyEngine off), and removes the driver an
// older version registered for its progressive trigger option. SteamVR must be closed. Prints one line of JSON.
const { applyEngine, removeOldFingersDriver } = require("./engine");

let result;
try { result = Object.assign(applyEngine(false), { oldFingersDriver: removeOldFingersDriver() }); }
catch (e) { result = { ok: false, reason: String(e && e.message || e) }; }
process.stdout.write(JSON.stringify(result) + "\n");
process.exitCode = result.ok ? 0 : 1;
