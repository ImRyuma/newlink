"use strict";
// NewLink's VRCFaceTracking module (vrcft/NewLinkModule.cs, built by vrcft/build.ps1): shipped in the app under
// vrcft/<module id>/, installed on request into VRCFaceTracking's module folder
// (%APPDATA%\VRCFaceTracking\CustomLibs\<module id>). VRCFaceTracking loads modules when it starts.
const fs = require("fs");
const path = require("path");

const MODULE_ID = "0516bf5e-d33d-4b00-bb27-bbd3a9ea56ef";
const FILES = ["NewLinkVRCFT.dll", "module.json"];

/** Folder of the module shipped with the app (root = resources/app, same layout as the repository). */
function bundled(root) {
  const dir = path.join(root, "vrcft", MODULE_ID);
  return FILES.every((f) => fs.existsSync(path.join(dir, f))) ? dir : null;
}

function customLibs(appData) { return path.join(appData, "VRCFaceTracking", "CustomLibs"); }

function same(a, b) {
  try { return fs.readFileSync(a).equals(fs.readFileSync(b)); } catch (_) { return false; }
}

// Modules that give VRCFaceTracking the eyes and face of the headsets NewLink streams. VRCFaceTracking gives the eyes
// and the face each to the first module that starts: Virtual Desktop's starts whenever its streamer runs (even with
// the headset on NewLink) and then sends nothing, which freezes the eyes, brows and mouth.
const COMPETING = /pico|virtual\s*desktop|alvr|alxr|quest|meta\b|steam\s*link/i;

/** Other installed modules that read face data for the same headsets (eyes and face go to only one): their names. */
function otherPicoModules(appData) {
  const out = [];
  let dirs = [];
  try { dirs = fs.readdirSync(customLibs(appData), { withFileTypes: true }).filter((d) => d.isDirectory()); } catch (_) { return out; }
  for (const d of dirs) {
    if (d.name === MODULE_ID) continue;
    try {
      const meta = JSON.parse(fs.readFileSync(path.join(customLibs(appData), d.name, "module.json"), "utf8").replace(/^﻿/, ""));
      const name = String(meta.ModuleName || "");
      if (COMPETING.test(name + " " + (meta.DllFileName || ""))) out.push(name || d.name);
    } catch (_) { /* not a module folder */ }
  }
  return out;
}

/**
 * State for the interface: {available (shipped with this build), vrcft (VRCFaceTracking has run on this PC),
 * installed, upToDate, others (other face tracking modules for the same headsets)}.
 */
function status({ root, appData }) {
  const src = bundled(root);
  const dest = path.join(customLibs(appData), MODULE_ID);
  const installed = FILES.every((f) => fs.existsSync(path.join(dest, f)));
  return {
    available: !!src,
    vrcft: fs.existsSync(path.join(appData, "VRCFaceTracking")),
    installed,
    upToDate: !!src && installed && same(path.join(src, FILES[0]), path.join(dest, FILES[0])),
    others: otherPicoModules(appData),
  };
}

/** Copies the module into VRCFaceTracking's module folder. {ok} or {ok:false, reason: missing|in-use|error}. */
function install({ root, appData, fsx = fs }) {
  const src = bundled(root);
  if (!src) return { ok: false, reason: "missing" };
  const dest = path.join(customLibs(appData), MODULE_ID);
  try {
    fsx.mkdirSync(dest, { recursive: true });
    for (const f of FILES) fsx.copyFileSync(path.join(src, f), path.join(dest, f));
    return { ok: true };
  } catch (e) {
    // VRCFaceTracking keeps the DLL of a loaded module open.
    if (["EBUSY", "EPERM", "EACCES"].includes(e.code)) return { ok: false, reason: "in-use" };
    return { ok: false, reason: "error", error: String(e.message || e) };
  }
}

module.exports = { MODULE_ID, bundled, status, install, otherPicoModules };
