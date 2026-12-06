"use strict";
const assert = require("assert");
const fs = require("fs");
const os = require("os");
const path = require("path");
const { readJsonFile, writeJsonFile } = require("../src/config/store");

const tmp = () => fs.mkdtempSync(path.join(os.tmpdir(), "newlink-store-"));

module.exports = [
  ["reads settings with a byte order mark and keeps an unreadable file aside", () => {
    const dir = tmp(), file = path.join(dir, "settings.json");
    assert.strictEqual(readJsonFile(file).status, "missing");
    fs.writeFileSync(file, "﻿" + JSON.stringify({ steamvr: { progressiveTrigger: true } }));
    assert.deepStrictEqual(readJsonFile(file), { value: { steamvr: { progressiveTrigger: true } }, status: "ok" });
    fs.writeFileSync(file, '{"general": {');
    const r = readJsonFile(file);
    assert.strictEqual(r.status, "unreadable");
    assert.strictEqual(fs.readFileSync(r.keptAs, "utf8"), '{"general": {', "the broken file is kept, not lost");
    fs.rmSync(dir, { recursive: true, force: true });
  }],
  ["writes through a temporary file and falls back when Windows refuses the rename", () => {
    const dir = tmp(), file = path.join(dir, "settings.json");
    assert.deepStrictEqual(writeJsonFile(file, { a: 1 }), { ok: true, attempts: 1, fallback: false });
    assert.deepStrictEqual(JSON.parse(fs.readFileSync(file, "utf8")), { a: 1 });
    let refusals = 2;
    const busy = Object.assign({}, fs, { renameSync: (a, b) => { if (refusals-- > 0) { const e = new Error("busy"); e.code = "EPERM"; throw e; } return fs.renameSync(a, b); } });
    assert.deepStrictEqual(writeJsonFile(file, { a: 2 }, { fs: busy, retryMs: 0 }), { ok: true, attempts: 3, fallback: false });
    const locked = Object.assign({}, fs, { renameSync: () => { const e = new Error("locked"); e.code = "EBUSY"; throw e; } });
    assert.deepStrictEqual(writeJsonFile(file, { a: 3 }, { fs: locked, retryMs: 0 }), { ok: true, attempts: 5, fallback: true });
    assert.deepStrictEqual(JSON.parse(fs.readFileSync(file, "utf8")), { a: 3 });
    assert.ok(!fs.existsSync(file + ".tmp"));
    fs.rmSync(dir, { recursive: true, force: true });
  }],
];
