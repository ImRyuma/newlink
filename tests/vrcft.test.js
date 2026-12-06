"use strict";
const assert = require("assert");
const fs = require("fs");
const os = require("os");
const path = require("path");
const vrcft = require("../src/service/vrcft");

function setup() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "newlink-vrcft-"));
  const root = path.join(dir, "app"), appData = path.join(dir, "appdata");
  const src = path.join(root, "vrcft", vrcft.MODULE_ID);
  fs.mkdirSync(src, { recursive: true });
  fs.writeFileSync(path.join(src, "NewLinkVRCFT.dll"), "v1");
  fs.writeFileSync(path.join(src, "module.json"), JSON.stringify({ ModuleName: "NewLink (PICO)" }));
  fs.mkdirSync(path.join(appData, "VRCFaceTracking", "CustomLibs"), { recursive: true });
  return { dir, root, appData, src };
}

module.exports = [
  ["installs the shipped module into VRCFaceTracking and tells when it is outdated", () => {
    const { dir, root, appData, src } = setup();
    assert.deepStrictEqual(vrcft.status({ root, appData }), { available: true, vrcft: true, installed: false, upToDate: false, others: [] });
    assert.deepStrictEqual(vrcft.install({ root, appData }), { ok: true });
    assert.ok(fs.existsSync(path.join(appData, "VRCFaceTracking", "CustomLibs", vrcft.MODULE_ID, "NewLinkVRCFT.dll")));
    assert.strictEqual(vrcft.status({ root, appData }).upToDate, true);
    fs.writeFileSync(path.join(src, "NewLinkVRCFT.dll"), "v2");
    const s = vrcft.status({ root, appData });
    assert.ok(s.installed && !s.upToDate, "a newer NewLink ships a newer module");
    fs.rmSync(dir, { recursive: true, force: true });
  }],
  ["lists other face tracking modules for the same headsets and reports a module VRCFaceTracking holds open", () => {
    const { dir, root, appData } = setup();
    const other = path.join(appData, "VRCFaceTracking", "CustomLibs", "abc");
    fs.mkdirSync(other);
    fs.writeFileSync(path.join(other, "module.json"), "﻿" + JSON.stringify({ ModuleName: "Pico 4 Pro / Enterprise", DllFileName: "Pico4SAFTExtTrackingModule.dll" }));
    const alvr = path.join(appData, "VRCFaceTracking", "CustomLibs", "def");
    fs.mkdirSync(alvr);
    fs.writeFileSync(path.join(alvr, "module.json"), JSON.stringify({ ModuleName: "ALVR Module", DllFileName: "ALVRModule.dll" }));
    const vd = path.join(appData, "VRCFaceTracking", "CustomLibs", "ghi");
    fs.mkdirSync(vd);
    fs.writeFileSync(path.join(vd, "module.json"), JSON.stringify({ ModuleName: "Virtual Desktop", DllFileName: "VirtualDesktop.FaceTracking.dll" }));
    const other2 = path.join(appData, "VRCFaceTracking", "CustomLibs", "jkl");
    fs.mkdirSync(other2);
    fs.writeFileSync(path.join(other2, "module.json"), JSON.stringify({ ModuleName: "Vive SRanipal", DllFileName: "SRanipalExtTrackingModule.dll" }));
    assert.deepStrictEqual(vrcft.status({ root, appData }).others.sort(), ["ALVR Module", "Pico 4 Pro / Enterprise", "Virtual Desktop"]);
    const busy = Object.assign({}, fs, { copyFileSync: () => { const e = new Error("busy"); e.code = "EBUSY"; throw e; } });
    assert.deepStrictEqual(vrcft.install({ root, appData, fsx: busy }), { ok: false, reason: "in-use" });
    assert.deepStrictEqual(vrcft.install({ root: path.join(dir, "none"), appData }), { ok: false, reason: "missing" });
    fs.rmSync(dir, { recursive: true, force: true });
  }],
];
