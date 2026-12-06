"use strict";
// settings.json, schema 2: settings that belong to the app and the PC ("global") are kept apart from those that belong
// to one headset ("profiles", one per registered headset), so two headsets keep their own streaming, audio, controller
// and tracking settings.
//
//   { schema: 2,
//     global:   { general, steamvr, logger, ..., lastUsedDeviceId },
//     headsets: { <deviceId>: { modelId, reportedName, customName, addedAt, capabilities } },
//     profiles: { <deviceId>: { game, video, audio, lab, engine, bodyPoints, controllerOffset, ... } },
//     aliases:  { <deviceId>: <deviceId it was merged into> } }
//
// A deviceId never holds the headset's serial number: it is a hash of the identifier the headset sends (deviceKey),
// so settings.json and the logs can be shared without it. "default" is the profile used before any headset is known.
//
// The rest of NewLink keeps working on one flat object (view): the global settings plus one headset's profile. split
// puts a flat object back into the file. A schema 1 file (the flat object itself) becomes the profile of the headset
// paired at the time (migrate).
const crypto = require("crypto");

const SCHEMA = 2;
const DEFAULT_PROFILE = "default";
// Top-level groups of the flat settings that belong to a headset; everything else is global.
const PROFILE_KEYS = ["game", "desktop", "video", "audio", "lab", "engine", "bodyPoints", "controllerOffset"];
// Kept in the file's global part but not shown in the flat view.
const META_KEYS = ["lastUsedDeviceId"];
const ID = /^(default|hs-[0-9a-f]{16})$/;

const clone = (v) => (v === undefined ? undefined : JSON.parse(JSON.stringify(v)));
function setPath(o, dotted, value) {
  const keys = dotted.split(".");
  for (const k of keys.slice(0, -1)) o = o[k] = o[k] && typeof o[k] === "object" ? o[k] : {};
  o[keys[keys.length - 1]] = clone(value);
}

/** Stable, anonymous key for a headset identifier (null without one). */
function deviceKey(rawId) {
  const raw = String(rawId || "").trim();
  if (!raw) return null;
  return "hs-" + crypto.createHash("sha256").update("newlink-headset:" + raw).digest("hex").slice(0, 16);
}

function isProfileFile(f) {
  return !!(f && f.schema === SCHEMA && f.global && typeof f.global === "object" && f.profiles && typeof f.profiles === "object");
}

/** Headset entry as kept in the file: reportedName is what the headset calls itself, customName the user's name. */
// via lists how the headset was seen: "app" (NewLink's headset app), or "pico" in files of older NewLink versions, which
// could also stream through another app with its own identifiers: such a headset has two entries until the user merges them.
const VIA = ["pico", "app"];
const NAME_MAX = 40;
function headsetEntry(o = {}, now = new Date()) {
  const e = { modelId: o.modelId || "unknown", reportedName: o.reportedName || null, customName: o.customName || null,
    addedAt: o.addedAt || now.toISOString() };
  const via = (o.via || []).filter((v) => VIA.includes(v));
  if (via.length) e.via = [...new Set(via)].sort();
  return e;
}

/** A schema 1 settings object (flat) as a schema 2 file; the profile goes to o.deviceId (raw) or to "default". */
function migrate(flat, o = {}) {
  const f = { schema: SCHEMA, global: {}, headsets: {}, profiles: {} };
  const id = deviceKey(o.deviceId) || DEFAULT_PROFILE;
  const profile = {};
  for (const [k, v] of Object.entries(flat || {})) {
    if (PROFILE_KEYS.includes(k)) profile[k] = clone(v);
    else f.global[k] = clone(v);
  }
  f.profiles[id] = profile;
  if (id !== DEFAULT_PROFILE) f.headsets[id] = headsetEntry({ modelId: o.modelId, reportedName: o.reportedName }, o.now);
  f.global.lastUsedDeviceId = id;
  f.global.migratedFromSchema1 = (o.now || new Date()).toISOString();
  return f;
}

/** Makes any parsed file usable (missing parts, a profile for lastUsedDeviceId); returns the same object. */
function normalize(f) {
  f.headsets = f.headsets && typeof f.headsets === "object" ? f.headsets : {};
  for (const id of Object.keys(f.profiles)) if (!ID.test(id) || !f.profiles[id] || typeof f.profiles[id] !== "object") delete f.profiles[id];
  for (const id of Object.keys(f.headsets)) if (!ID.test(id) || id === DEFAULT_PROFILE) delete f.headsets[id];
  // Entries written before reportedName existed held the reported name as customName.
  for (const h of Object.values(f.headsets)) if (h && !("reportedName" in h)) { h.reportedName = h.customName || null; h.customName = null; }
  // aliases: identifiers of merged entries, pointing to the entry they were merged into.
  f.aliases = f.aliases && typeof f.aliases === "object" ? f.aliases : {};
  for (const [from, to] of Object.entries(f.aliases)) if (!ID.test(from) || !f.headsets[to] || f.headsets[from]) delete f.aliases[from];
  // Older versions had a "super resolution" switch that only turned the sharpness slider on; the slider alone stays,
  // at 0 when the switch was off.
  for (const p of Object.values(f.profiles)) {
    if (p.game && "superResolution" in p.game) {
      if (!p.game.superResolution) p.game.sharpenRate = 0;
      delete p.game.superResolution;
    }
    if (p.lab) delete p.lab.superResolution;
  }
  if (!Object.keys(f.profiles).length) f.profiles[DEFAULT_PROFILE] = {};
  if (!f.profiles[f.global.lastUsedDeviceId]) f.global.lastUsedDeviceId = Object.keys(f.profiles)[0];
  return f;
}

/** The flat settings for one profile: a copy of the global settings with that profile's groups on top. */
function view(f, id) {
  const out = {};
  for (const [k, v] of Object.entries(f.global)) if (!META_KEYS.includes(k) && !PROFILE_KEYS.includes(k)) out[k] = clone(v);
  for (const [k, v] of Object.entries(f.profiles[id] || {})) if (PROFILE_KEYS.includes(k)) out[k] = clone(v);
  return out;
}

/** Writes flat settings back: profile groups into profiles[id], the rest into global. Returns f. */
function split(f, flat, id) {
  const profile = {};
  const meta = {};
  for (const k of META_KEYS) if (k in f.global) meta[k] = f.global[k];
  const global = {};
  for (const [k, v] of Object.entries(flat || {})) {
    if (PROFILE_KEYS.includes(k)) profile[k] = clone(v);
    else if (!META_KEYS.includes(k)) global[k] = clone(v);
  }
  f.global = Object.assign(global, meta);
  f.profiles[id] = profile;
  return f;
}

/**
 * The profile for a headset, created when it is new: a copy of o.from (by default the last used profile), so a new
 * headset starts with the settings the user had, then o.preset on top (dotted keys, e.g. the recommended streaming
 * preset of its model). Returns {id, created}.
 */
function ensureProfile(f, id, o = {}) {
  if (!ID.test(id || "")) throw new Error("invalid profile id");
  let created = false;
  if (!f.profiles[id]) {
    const from = f.profiles[o.from] ? o.from : f.global.lastUsedDeviceId;
    f.profiles[id] = clone(f.profiles[from] || {});
    for (const [k, v] of Object.entries(o.preset || {})) setPath(f.profiles[id], k, v);
    created = true;
  }
  if (id !== DEFAULT_PROFILE) {
    const prev = f.headsets[id] || {};
    f.headsets[id] = Object.assign(prev, headsetEntry({ modelId: o.modelId && o.modelId !== "unknown" ? o.modelId : prev.modelId,
      reportedName: o.reportedName || prev.reportedName, customName: prev.customName, addedAt: prev.addedAt,
      via: (prev.via || []).concat(o.via || []) }, o.now));
  }
  return { id, created };
}

/** The entry an identifier stands for: itself, or the entry it was merged into. */
function resolve(f, id) {
  for (let i = 0; i < 8 && f.aliases && f.aliases[id]; i++) id = f.aliases[id];
  return id;
}

/** The user's name for a headset ("" or null clears it). Returns the name kept. */
function rename(f, id, name) {
  const h = f.headsets[id];
  if (!h) throw new Error("unknown headset");
  const n = String(name == null ? "" : name).replace(/[\u0000-\u001f\u007f]/g, "").trim().slice(0, NAME_MAX);
  h.customName = n || null;
  return h.customName;
}

/**
 * The same headset seen under two identifiers (an older NewLink version's entry and NewLink's app): `from` is merged into `into`, whose
 * settings stay; the user's name and the reported capabilities are taken from `from` when `into` has none. `from`
 * then stands for `into` (aliases), so the headset keeps one profile whichever way it connects.
 */
function merge(f, from, into) {
  if (from === into || !f.headsets[from] || !f.headsets[into]) throw new Error("cannot merge these profiles");
  const a = f.headsets[from], b = f.headsets[into];
  if (!b.customName && a.customName) b.customName = a.customName;
  if (!b.reportedName && a.reportedName) b.reportedName = a.reportedName;
  if ((!b.modelId || b.modelId === "unknown") && a.modelId) b.modelId = a.modelId;
  if (!b.capabilities && a.capabilities) { b.capabilities = a.capabilities; b.capabilitiesAt = a.capabilitiesAt; }
  const via = [...new Set((b.via || []).concat(a.via || []))].sort();
  if (via.length) b.via = via;
  if (a.addedAt && (!b.addedAt || a.addedAt < b.addedAt)) b.addedAt = a.addedAt;
  delete f.headsets[from];
  delete f.profiles[from];
  for (const [k, v] of Object.entries(f.aliases)) if (v === from) f.aliases[k] = into;
  f.aliases[from] = into;
  if (f.global.lastUsedDeviceId === from) f.global.lastUsedDeviceId = into;
  return into;
}

/** Removes a headset and its settings; it gets a new profile if it connects again. */
function forget(f, id) {
  if (id === DEFAULT_PROFILE || !f.headsets[id]) throw new Error("unknown headset");
  delete f.headsets[id];
  delete f.profiles[id];
  for (const [k, v] of Object.entries(f.aliases)) if (v === id) delete f.aliases[k];
  if (!Object.keys(f.profiles).length) f.profiles[DEFAULT_PROFILE] = {};
  if (!f.profiles[f.global.lastUsedDeviceId]) f.global.lastUsedDeviceId = Object.keys(f.profiles)[0];
}

/**
 * What a headset reported about itself (src/service/headset-control.js, decodeCapabilities), kept with it so the
 * settings can be shown for it while it is offline. Returns true when it changed.
 */
function setCapabilities(f, id, caps, now = new Date()) {
  const h = f.headsets[id];
  if (!h || !caps) return false;
  if (JSON.stringify(h.capabilities) === JSON.stringify(caps)) return false;
  h.capabilities = clone(caps);
  h.capabilitiesAt = now.toISOString();
  return true;
}

/** Registered headsets, in the file's order. */
function listHeadsets(f) {
  return Object.entries(f.headsets).map(([id, h]) => Object.assign({ id }, h));
}

module.exports = { SCHEMA, DEFAULT_PROFILE, PROFILE_KEYS, deviceKey, isProfileFile, migrate, normalize, view, split, ensureProfile,
  setCapabilities, listHeadsets, resolve, rename, merge, forget };
