"use strict";
const assert = require("assert");
const p = require("../src/config/profiles");

const flat = () => ({
  game: { resolution: "hd", bitrate: { hd: 150 }, colorMode: "hsv1_4" },
  audio: { mic: true },
  engine: { mode: "newlink", headsetApp: "newlink" },
  general: { language: "fr", autoConnect: true },
  steamvr: { launchMode: "steam" },
  logger: { enabled: true },
  bodyPoints: { waist: true },
});
const now = new Date("2026-11-28T10:00:00Z");

module.exports = [
  ["deviceKey is stable, anonymous and empty without an identifier", () => {
    const k = p.deviceKey("SERIAL-123");
    assert.match(k, /^hs-[0-9a-f]{16}$/);
    assert.strictEqual(p.deviceKey("SERIAL-123"), k);
    assert.notStrictEqual(p.deviceKey("SERIAL-124"), k);
    assert.ok(!k.includes("SERIAL"));
    assert.strictEqual(p.deviceKey(""), null);
    assert.strictEqual(p.deviceKey(null), null);
  }],
  ["migrates schema 1 settings into the paired headset's profile", () => {
    const f = p.normalize(p.migrate(flat(), { deviceId: "SERIAL-123", modelId: "pico4pro", reportedName: "PICO 4 Pro", now }));
    const id = p.deviceKey("SERIAL-123");
    assert.ok(p.isProfileFile(f));
    assert.strictEqual(f.global.lastUsedDeviceId, id);
    assert.deepStrictEqual(Object.keys(f.profiles), [id]);
    assert.deepStrictEqual(f.profiles[id].game, flat().game);
    assert.deepStrictEqual(f.profiles[id].engine, flat().engine);
    assert.strictEqual(f.global.general.language, "fr");
    assert.ok(!("game" in f.global));
    assert.deepStrictEqual(f.headsets[id], { modelId: "pico4pro", reportedName: "PICO 4 Pro", customName: null, addedAt: now.toISOString() });
    assert.ok(!JSON.stringify(f).includes("SERIAL-123"));
    // The flat view gives back exactly what was there.
    const v = p.view(f, id);
    delete v.migratedFromSchema1;
    assert.deepStrictEqual(v, flat());
  }],
  ["without a paired headset the settings go to the default profile", () => {
    const f = p.normalize(p.migrate(flat(), { now }));
    assert.strictEqual(f.global.lastUsedDeviceId, "default");
    assert.deepStrictEqual(f.headsets, {});
  }],
  ["split writes changes back to the right part", () => {
    const f = p.normalize(p.migrate(flat(), { now }));
    const v = p.view(f, "default");
    v.game.resolution = "uhd";
    v.general.language = "ja";
    p.split(f, v, "default");
    assert.strictEqual(f.profiles.default.game.resolution, "uhd");
    assert.strictEqual(f.global.general.language, "ja");
    assert.strictEqual(f.global.lastUsedDeviceId, "default");   // kept although not in the view
    assert.ok(!("lastUsedDeviceId" in v));
  }],
  ["a new headset starts from the current profile, then keeps its own settings", () => {
    const f = p.normalize(p.migrate(flat(), { deviceId: "A", now }));
    const a = p.deviceKey("A"), b = p.deviceKey("B");
    assert.deepStrictEqual(p.ensureProfile(f, b, { from: a, modelId: "quest3", reportedName: "Quest 3", now }), { id: b, created: true });
    const vb = p.view(f, b);
    assert.strictEqual(vb.game.resolution, "hd");
    vb.game.resolution = "sd";
    p.split(f, vb, b);
    assert.strictEqual(f.profiles[a].game.resolution, "hd");
    assert.strictEqual(f.profiles[b].game.resolution, "sd");
    assert.strictEqual(p.ensureProfile(f, b, { modelId: "unknown" }).created, false);
    assert.strictEqual(f.headsets[b].modelId, "quest3");          // an unknown model never replaces a known one
    f.headsets[b].customName = "Quest de Lou";
    p.ensureProfile(f, b, { reportedName: "Meta Quest 3" });
    assert.strictEqual(f.headsets[b].customName, "Quest de Lou"); // the user's name stays
    assert.strictEqual(f.headsets[b].reportedName, "Meta Quest 3");
    assert.deepStrictEqual(p.listHeadsets(f).map((h) => h.id), [a, b]);
  }],
  ["normalize repairs a damaged file", () => {
    const f = p.normalize({ schema: 2, global: { lastUsedDeviceId: "hs-0000000000000000" }, profiles: { "../x": {}, default: null } });
    assert.deepStrictEqual(Object.keys(f.profiles), ["default"]);
    assert.strictEqual(f.global.lastUsedDeviceId, "default");
    assert.throws(() => p.ensureProfile(f, "../evil"));
  }],
  ["turns the old super-resolution switch into the sharpness slider alone", () => {
    const f = p.normalize({ schema: 2, global: { lastUsedDeviceId: "default" }, profiles: {
      default: { game: { superResolution: false, sharpenRate: 75 }, lab: { superResolution: false } },
      "hs-0000000000000001": { game: { superResolution: true, sharpenRate: 90 }, lab: { superResolution: true } } } });
    assert.deepStrictEqual(f.profiles.default, { game: { sharpenRate: 0 }, lab: {} });
    assert.deepStrictEqual(f.profiles["hs-0000000000000001"], { game: { sharpenRate: 90 }, lab: {} });
  }],
  ['keeps what a headset reported with it', () => {
    const f = p.normalize(p.migrate(flat(), { deviceId: 'A', now }));
    const a = p.deviceKey('A');
    const caps = { system: 'PICO 4 Pro', features: ['edgeWarp'] };
    assert.strictEqual(p.setCapabilities(f, a, caps, now), true);
    assert.strictEqual(p.setCapabilities(f, a, { system: 'PICO 4 Pro', features: ['edgeWarp'] }, now), false);
    assert.deepStrictEqual(f.headsets[a].capabilities, caps);
    assert.strictEqual(p.setCapabilities(f, 'default', caps), false);   // only registered headsets
  }],
  ["renames a headset, with a bounded name", () => {
    const f = p.normalize(p.migrate(flat(), { deviceId: "A", now }));
    const a = p.deviceKey("A");
    assert.strictEqual(p.rename(f, a, "  Casque\n salon  "), "Casque salon");
    assert.strictEqual(p.rename(f, a, "x".repeat(80)).length, 40);
    assert.strictEqual(p.rename(f, a, ""), null);
    assert.throws(() => p.rename(f, "default", "x"));
  }],
  ["merges the two identities of one headset", () => {
    const f = p.normalize(p.migrate(flat(), { deviceId: "pico-id", modelId: "pico4pro", now }));
    const pico = p.deviceKey("pico-id"), app = p.deviceKey("app-id");
    p.ensureProfile(f, pico, { via: ["pico"] });
    p.ensureProfile(f, app, { from: pico, modelId: "unknown", via: ["app"], now });
    p.setCapabilities(f, app, { system: "PICO 4 Pro HMD" }, now);
    f.profiles[app].game.resolution = "uhd";
    f.global.lastUsedDeviceId = app;
    assert.strictEqual(p.merge(f, app, pico), pico);
    assert.deepStrictEqual(Object.keys(f.headsets), [pico]);
    assert.ok(!f.profiles[app]);
    assert.strictEqual(f.profiles[pico].game.resolution, "hd");        // the kept profile's settings stay
    assert.deepStrictEqual(f.headsets[pico].via, ["app", "pico"]);
    assert.strictEqual(f.headsets[pico].capabilities.system, "PICO 4 Pro HMD");
    assert.strictEqual(f.global.lastUsedDeviceId, pico);
    assert.strictEqual(p.resolve(f, app), pico);
    assert.strictEqual(p.resolve(f, pico), pico);
    // Survives a reload, and an alias whose target was forgotten is dropped.
    const g = p.normalize(JSON.parse(JSON.stringify(f)));
    assert.strictEqual(p.resolve(g, app), pico);
    p.forget(g, pico);
    assert.deepStrictEqual(g.aliases, {});
    assert.deepStrictEqual(Object.keys(g.profiles), ["default"]);
    assert.strictEqual(g.global.lastUsedDeviceId, "default");
    assert.throws(() => p.merge(g, "default", pico));
  }],
  ["a new headset starts from its model's preset on top of the copied settings", () => {
    const f = p.migrate(flat());
    const a = p.deviceKey("A"), b = p.deviceKey("B");
    p.ensureProfile(f, a);
    p.ensureProfile(f, b, { from: a, modelId: "quest2", preset: { "game.resolution": "sd", "game.bitrate.sd": 150 } });
    assert.strictEqual(f.profiles[b].game.resolution, "sd");
    assert.strictEqual(f.profiles[b].game.bitrate.sd, 150);
    assert.strictEqual(f.profiles[b].game.colorMode, "hsv1_4", "other settings are copied");
    assert.strictEqual(f.profiles[a].game.resolution, "hd", "the source profile is left alone");
    p.ensureProfile(f, b, { preset: { "game.resolution": "hd" } });
    assert.strictEqual(f.profiles[b].game.resolution, "sd", "an existing profile keeps its settings");
  }],
];
