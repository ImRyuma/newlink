"use strict";
// Minimal test runner (no dependency): every tests/*.test.js exports [name, fn] pairs; fn may be async and may
// return "skip: why".
const fs = require("fs");
const path = require("path");

(async () => {
  let passed = 0, failed = 0, skipped = 0;
  for (const file of fs.readdirSync(__dirname).filter((f) => f.endsWith(".test.js")).sort()) {
    for (const [name, fn] of require(path.join(__dirname, file))) {
      try {
        const r = await fn();
        if (typeof r === "string" && r.startsWith("skip")) { skipped++; console.log("SKIP " + file + " > " + name + " (" + r + ")"); }
        else { passed++; console.log("ok   " + file + " > " + name); }
      } catch (e) {
        failed++;
        console.log("FAIL " + file + " > " + name + "\n     " + (e && e.stack || e).toString().split("\n").slice(0, 3).join("\n     "));
      }
    }
  }
  console.log(`\n${passed} passed, ${failed} failed, ${skipped} skipped`);
  process.exitCode = failed ? 1 : 0;
})();
