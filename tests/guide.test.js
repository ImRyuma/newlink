"use strict";
const assert = require("assert");
const fs = require("fs");
const os = require("os");
const path = require("path");
const guide = require("../src/config/guide");
const { readJsonFile, writeJsonFile } = require("../src/config/store");

module.exports = [
  ["opens the getting-started guide on a fresh install only", () => {
    // No settings.json yet: a fresh install.
    const fresh = guide.markFirstStart({ general: {} }, "missing");
    assert.deepStrictEqual(fresh.ui, { guide: "pending" });
    assert.strictEqual(guide.shouldShow(fresh), true);
    // An update of an older NewLink: its settings.json has no ui.guide, and the guide stays closed.
    const updated = guide.markFirstStart({ general: {} }, "ok");
    assert.strictEqual(guide.shouldShow(updated), false);
    assert.strictEqual("guide" in updated.ui, false);
    // An unreadable file is not a fresh install either.
    assert.strictEqual(guide.shouldShow(guide.markFirstStart({}, "unreadable")), false);
    assert.strictEqual(guide.shouldShow(null), false);
    assert.strictEqual(guide.shouldShow({}), false);
  }],
  ["shows the guide once: finished or skipped, it does not open again", () => {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), "newlink-guide-"));
    const file = path.join(dir, "settings.json");
    const start = () => { const r = readJsonFile(file); return guide.markFirstStart(r.value || {}, r.status); };
    const setPath = (o, dotted, v) => { const ks = dotted.split("."); const last = ks.pop(); for (const k of ks) o = o[k] = o[k] || {}; o[last] = v; };
    for (const completed of [true, false]) {
      fs.rmSync(file, { force: true });
      let s = start();
      assert.strictEqual(guide.shouldShow(s), true, "first start");
      writeJsonFile(file, s);
      // Closed before its end (the app quit during the tour): it opens again at the next start.
      s = start();
      assert.strictEqual(guide.shouldShow(s), true, "still pending after a start without closing it");
      const change = guide.closed(completed);
      assert.deepStrictEqual(change, { "ui.guide": completed ? "done" : "skipped" });
      for (const [k, v] of Object.entries(change)) setPath(s, k, v);
      writeJsonFile(file, s);
      s = start();
      assert.strictEqual(s.ui.guide, completed ? "done" : "skipped");
      assert.strictEqual(guide.shouldShow(s), false, "never again once " + (completed ? "finished" : "skipped"));
    }
    fs.rmSync(dir, { recursive: true, force: true });
  }],
  ["keeps an unknown guide state from showing the guide", () => {
    const s = guide.markFirstStart({ ui: { guide: "whatever", other: 1 } }, "ok");
    assert.deepStrictEqual(s.ui, { other: 1 });
    assert.strictEqual(guide.shouldShow(s), false);
  }],
];
