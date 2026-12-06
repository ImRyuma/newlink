"use strict";
// Streaming presets (presets.json): apply one to the settings, or find which preset the settings match.
const fs = require("fs");
const path = require("path");

const DEFAULT_FILE = path.join(__dirname, "..", "..", "presets.json");

function loadPresets(file = DEFAULT_FILE) {
  const data = JSON.parse(fs.readFileSync(file, "utf8"));
  for (const p of data.presets) {
    if (!p.id || !p.settings) throw new Error("preset without id or settings in " + file);
  }
  return data.presets;
}

function setPath(obj, dotted, value) {
  const keys = dotted.split(".");
  let o = obj;
  for (const k of keys.slice(0, -1)) {
    if (typeof o[k] !== "object" || o[k] === null) o[k] = {};
    o = o[k];
  }
  o[keys[keys.length - 1]] = value;
}

function getPath(obj, dotted) {
  return dotted.split(".").reduce((o, k) => (o == null ? undefined : o[k]), obj);
}

/** Returns a copy of the settings with the preset applied; the input is not modified. */
function applyPreset(settings, preset) {
  const copy = JSON.parse(JSON.stringify(settings));
  for (const [k, v] of Object.entries(preset.settings)) setPath(copy, k, v);
  return copy;
}

/** id of the preset the settings currently match, or null (custom settings). */
function matchPreset(settings, presets) {
  const hit = presets.find((p) => Object.entries(p.settings).every(([k, v]) => getPath(settings, k) === v));
  return hit ? hit.id : null;
}

module.exports = { loadPresets, applyPreset, matchPreset, setPath, getPath };
